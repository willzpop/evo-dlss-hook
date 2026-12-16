@echo off
rem Builds build\version.dll (x64) with the MSVC toolchain (VS Build Tools).
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (echo vswhere.exe not found - install Visual Studio Build Tools with the C++ workload & exit /b 1)
set "VSPATH="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH (echo No MSVC x64 toolset found & exit /b 1)
call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

cd /d "%~dp0"
if not exist build mkdir build

ml64 /nologo /c /Fobuild\stubs.obj src\stubs.asm || exit /b 1
cl /nologo /c /O2 /MT /GS /W4 /wd4100 /std:c++17 /EHsc /DUNICODE /D_UNICODE /Fobuild\hook.obj src\hook.cpp || exit /b 1
link /nologo /DLL /MACHINE:X64 /OUT:build\version.dll /DEF:src\version.def /PDB:build\version.pdb /PDBALTPATH:%%_PDB%% /DEBUG:FULL /OPT:REF /OPT:ICF ^
     build\hook.obj build\stubs.obj kernel32.lib user32.lib gdi32.lib || exit /b 1
echo Built %CD%\build\version.dll
