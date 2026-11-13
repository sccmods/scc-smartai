@echo off
rem Offline check of the INI rules: runs every tuning rule over the retail INIs, prints samples + stats to out.txt.
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat" >nul 2>nul
cd /d "%~dp0"
cl /nologo /std:c++17 /O2 /MT /EHsc rules_test.cpp /Fe:rules_test.exe /link kernel32.lib >nul
if not exist rules_test.exe exit /b 1
"%~dp0rules_test.exe" "%~dp0.." "%~dp0..\..\work\vanilla_umd\src" > out.txt
powershell -NoProfile -Command "Get-Content out.txt -Tail 1"
