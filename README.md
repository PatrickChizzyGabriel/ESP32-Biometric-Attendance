# ESP32 Biometric Attendance System

An offline-first, fingerprint-based attendance system built on an ESP32 microcontroller,
with local microSD storage, DS3231 real-time clock, and optional cloud sync to Supabase
for real-time monitoring via a web dashboard.

- `ESP32_Biometric_Attendance_System_IV.ino` — device firmware (fingerprint enrolment/matching,
  keypad PIN backup, local admin web panel, offline-first storage, Supabase sync)
- `supabase_schema.sql` — cloud database schema (courses, timetable, students, sessions, attendance)
- `supabase_auth_policies.sql` — Row-Level Security patch requiring an authenticated session for reads
- `index.html` — read-only, real-time web dashboard for monitoring attendance

**Live dashboard:** https://PatrickChizzyGabriel.github.io/esp32-biometric-attendance/
