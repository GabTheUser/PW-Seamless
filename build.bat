@echo off
rem Builds pw_seamless\build\winmm.dll and build\PW_Seamless_Setup.exe (x64, static CRT, no extra runtime needed)
setlocal
set "HERE=%~dp0"
set "VS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`call "%%VSWHERE%%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS ( echo Visual Studio C++ tools not found & exit /b 1 )
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
if not exist "%HERE%build" mkdir "%HERE%build"
pushd "%HERE%build"
cl /nologo /O2 /MT /EHsc /std:c++17 /utf-8 /W3 /LD "%HERE%src\pw_scout.cpp" /Fe:winmm.dll /link user32.lib
if errorlevel 1 ( popd & exit /b 1 )
rem Installer + settings window with the DLL inside: build\PW_Seamless_Setup.exe
rc /nologo /fo pw_setup.res "%HERE%src\setup\pw_setup.rc"
if errorlevel 1 ( popd & exit /b 1 )
cl /nologo /O2 /MT /EHsc /std:c++17 /utf-8 /W3 "%HERE%src\setup\pw_setup.cpp" pw_setup.res /Fe:PW_Seamless_Setup.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTUAC:"level='asInvoker' uiAccess='false'"
set ERR=%ERRORLEVEL%
popd
exit /b %ERR%
