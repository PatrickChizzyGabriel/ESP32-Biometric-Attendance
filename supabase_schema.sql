-- ============================================================================
-- Biometric Attendance System — Supabase Schema
-- Run this once in the Supabase SQL Editor (Project > SQL Editor > New query).
-- ============================================================================
-- SECURITY MODEL (important — read before running):
--   - The ESP32 device writes using your Supabase "service_role" key. That key
--     bypasses Row Level Security entirely, so it must NEVER be put in the
--     dashboard's browser code. It only goes into the device's admin panel
--     (Wi-Fi & Supabase Settings page), which is only reachable over the
--     device's own password-protected hotspot.
--   - The browser dashboard uses the "anon" (public) key. The RLS policies
--     below only grant that key SELECT (read) access — no insert/update/
--     delete — so it's safe to embed directly in the dashboard's client-side
--     JavaScript.
-- ============================================================================

-- ---- COURSES ----
create table if not exists courses (
  code        text primary key,
  level       int not null,
  updated_at  timestamptz not null default now()
);

-- ---- TIMETABLE ----
create table if not exists timetable (
  id          bigserial primary key,
  day         int not null,              -- 0 = Sunday .. 6 = Saturday
  start_time  text not null,             -- "HH:MM"
  end_time    text not null,
  course_code text not null references courses(code) on delete cascade,
  updated_at  timestamptz not null default now(),
  unique (day, start_time, course_code)
);

-- ---- STUDENTS ----  (PIN is intentionally never a column here — never synced)
create table if not exists students (
  matric_no       text primary key,
  name            text not null,
  level           int not null,
  fingerprint_id  int,
  courses         text,     -- ';'-separated course codes, matches device format
  carryover       text,
  updated_at      timestamptz not null default now()
);

-- ---- SESSIONS ----
create table if not exists sessions (
  device_session_id int primary key,     -- matches the ESP32's own session ID
  course_code        text not null references courses(code) on delete cascade,
  session_date        text not null,      -- "DD/MM/YYYY" (kept as device sends it)
  day                text not null,
  start_time         text not null,
  end_time           text not null,
  type               text not null,       -- SCHEDULED | IMPROMPTU | MAKEUP | TUTORIAL | PRACTICAL | SEMINAR
  status             text not null,       -- UPCOMING | ACTIVE | ENDED
  updated_at         timestamptz not null default now()
);

-- ---- ATTENDANCE ----
create table if not exists attendance (
  id                 bigserial primary key,
  device_session_id  int not null references sessions(device_session_id) on delete cascade,
  attendance_date    text not null,
  day                text not null,
  course_code        text not null references courses(code) on delete cascade,
  matric_no          text not null references students(matric_no) on delete cascade,
  student_name       text not null,
  method             text not null,       -- FINGERPRINT | BACKUP_PIN
  attendance_time    text not null,       -- "HH:MM:SS"
  punctuality        text not null,       -- EARLY | LATE
  created_at         timestamptz not null default now(),
  unique (device_session_id, matric_no)
);

create index if not exists idx_attendance_session on attendance(device_session_id);
create index if not exists idx_attendance_matric on attendance(matric_no);
create index if not exists idx_sessions_course on sessions(course_code);
create index if not exists idx_sessions_status on sessions(status);
create index if not exists idx_timetable_day on timetable(day);

-- ---- Realtime: let the dashboard subscribe to live changes ----
alter publication supabase_realtime add table attendance;
alter publication supabase_realtime add table sessions;

-- ---- Row Level Security: LOGGED-IN admin only, everything else = service_role only ----
-- Read access now requires a real Supabase Auth session (auth.role() = 'authenticated'),
-- not just possession of the public anon key. The dashboard's login screen handles the
-- sign-in; see SETUP notes at the bottom of this file for creating the admin account.
alter table courses    enable row level security;
alter table timetable  enable row level security;
alter table students   enable row level security;
alter table sessions   enable row level security;
alter table attendance enable row level security;

create policy "Authenticated read access" on courses    for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on timetable  for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on students   for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on sessions   for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on attendance for select using (auth.role() = 'authenticated');

-- No insert/update/delete policies are created for anon/authenticated, so those
-- operations are denied by default under RLS. Only the service_role key
-- (used exclusively by the ESP32) can write, because service_role bypasses
-- RLS entirely by design in Supabase.

-- ---- Role grants ----
-- Tables created via raw SQL in the SQL Editor sometimes don't automatically
-- pick up Supabase's standard role grants. Without these, every request fails
-- with a Postgres 42501 "permission denied" error regardless of RLS policies
-- or which API key is used - RLS only ever narrows access that these grants
-- already allow, it never substitutes for them.
grant usage on schema public to anon, authenticated, service_role;

grant select, insert, update, delete on
  public.courses, public.timetable, public.students, public.sessions, public.attendance
to service_role;

grant select on
  public.courses, public.timetable, public.students, public.sessions, public.attendance
to anon, authenticated;

-- timetable.id and attendance.id are bigserial (backed by sequences) - INSERT
-- needs USAGE on those sequences too, or the very next error is the same 42501,
-- just for a sequence instead of a table.
grant usage, select on all sequences in schema public to service_role;

-- ============================================================================
-- SETUP: creating the admin login (do this once, in the Supabase dashboard UI,
-- not in SQL)
-- ============================================================================
-- 1. Go to Authentication -> Users -> "Add user" -> "Create new user".
--    Enter the admin's email and a password. Tick "Auto Confirm User" so no
--    confirmation email step is needed.
-- 2. Go to Authentication -> Providers -> Email, and turn OFF
--    "Allow new users to sign up". The dashboard only ever shows a login
--    form (no signup form), but disabling this too closes off the signup
--    API directly, so the only way in is the one account you just created.
-- 3. That's it - log into dashboard.html with that email/password.
-- ============================================================================
