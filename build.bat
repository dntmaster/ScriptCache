@echo off
rem Self-check, then the plugin into dist\ScriptCache\SKSE\Plugins (DLL + PDB). No libraries beyond Windows.
setlocal
rem The newest Visual Studio with the C++ x64 tools (vswhere ships with every Visual Studio installer).
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
set OUT=dist\ScriptCache\SKSE\Plugins
if not exist build mkdir build
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++20 /EHsc /utf-8 /W4 /DSELFTEST /Fobuild\selftest.obj /Febuild\selftest.exe ScriptCache.cpp >build\selftest.log 2>&1 || (type build\selftest.log & exit /b 1)
build\selftest.exe || exit /b 1
cl /nologo /std:c++20 /EHsc /utf-8 /W4 /O2 /MD /Zi /LD /Fobuild\ScriptCache.obj /Fdbuild\vc.pdb /Fe"%OUT%\ScriptCache.dll" ScriptCache.cpp ^
  /link /DEBUG:FULL /OPT:REF /OPT:ICF /PDB:"%OUT%\ScriptCache.pdb" /PDBALTPATH:ScriptCache.pdb /IMPLIB:build\ScriptCache.lib shell32.lib ole32.lib >build\cl.log 2>&1 || (type build\cl.log & exit /b 1)
dumpbin /nologo /exports "%OUT%\ScriptCache.dll" | findstr SKSEPlugin
