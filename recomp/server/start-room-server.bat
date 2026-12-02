@echo off
rem Starts the online room server (needs Python 3 from https://www.python.org). Leave the window open while you play.
cd /d "%~dp0"
where python >nul 2>nul
if %errorlevel%==0 (python room_server.py %*) else (py room_server.py %*)
pause
