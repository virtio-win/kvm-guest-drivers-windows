@echo off
if "%VIRTIO_WIN_NO_ARM%"=="" (
    call "%~dp0..\build\build.bat" "%~dp0viosnd.sln" "Win10 Win11" ARM64
    if errorlevel 1 exit /b 1
)
call "%~dp0..\build\build.bat" "%~dp0viosnd.sln" "Win10 Win11" x64 %*
