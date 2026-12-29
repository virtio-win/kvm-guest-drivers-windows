@echo off
setlocal
SET _BUILD_DISABLE_SDV=Yes
call "%~dp0buildAll.bat" %*
exit /B %errorlevel%
