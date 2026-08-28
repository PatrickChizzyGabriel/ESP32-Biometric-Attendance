-- ============================================================================
-- Patch: require a logged-in session to read data (run once, in SQL Editor)
-- ============================================================================
-- Your existing policies currently allow ANYONE holding the public anon key
-- to read (using (true)). This replaces them with a check that a real
-- Supabase Auth session exists (auth.role() = 'authenticated'). Safe to run
-- even though the old policies already exist - this drops them first.
-- ============================================================================

drop policy if exists "Public read access" on courses;
drop policy if exists "Public read access" on timetable;
drop policy if exists "Public read access" on students;
drop policy if exists "Public read access" on sessions;
drop policy if exists "Public read access" on attendance;

create policy "Authenticated read access" on courses    for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on timetable  for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on students   for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on sessions   for select using (auth.role() = 'authenticated');
create policy "Authenticated read access" on attendance for select using (auth.role() = 'authenticated');

-- ============================================================================
-- Then, in the Supabase dashboard UI (not SQL):
-- 1. Authentication -> Users -> Add user -> create the admin's email/password,
--    tick "Auto Confirm User".
-- 2. Authentication -> Providers -> Email -> turn OFF "Allow new users to
--    sign up", so that account is the only way in.
-- ============================================================================
