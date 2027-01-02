@echo off
setlocal
for %%T in (Win10 Win11) do (
    if not defined VIRTIO_WIN_NO_ARM (
        call ..\build\build.bat viovideo.sln %%T ARM64
        if errorlevel 1 exit /b 1
    )
    call ..\build\build.bat viovideo.sln %%T %*
    if errorlevel 1 exit /b 1
)

rem The shared build script treats Win11 and Win11_SDV as distinct targets.
set "check_args="
:next_arg
if "%~1"=="" goto :checks
if /i "%~1"=="Win10" exit /b 0
if /i not "%~1"=="Win11" set "check_args=%check_args% %1"
shift
goto :next_arg

:checks
call ..\build\build.bat sys\viovideo.vcxproj "Win11_SDV" %check_args%
exit /b %errorlevel%
