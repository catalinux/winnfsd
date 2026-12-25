@echo off
call "%~dp0run_tests.cmd" --race-only
exit /b %errorlevel%
