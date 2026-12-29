@echo off
pushd "%~dp0" || exit /b 1
call ..\build\clean.bat %*
pushd sys
call ..\..\build\clean.bat %*
popd
popd
