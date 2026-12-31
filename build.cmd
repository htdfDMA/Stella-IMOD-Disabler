@echo off
setlocal EnableExtensions

if "%BRAND_NAME%"=="" set "BRAND_NAME=Stella"
if "%BRAND_COLOR%"=="" set "BRAND_COLOR=FF96C8"
if "%BRAND_COLOR:~0,1%"=="#" set "BRAND_COLOR=%BRAND_COLOR:~1%"

set "APP_TITLE=%BRAND_NAME% IMOD Disabler"
set "APP_EXE=%APP_TITLE%.exe"

echo Building %APP_EXE% (BRAND_NAME=%BRAND_NAME%, BRAND_COLOR=#%BRAND_COLOR%)...

where cl.exe >nul 2>&1
if not errorlevel 1 goto :have_msvc

set "VCVARS="
if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
    for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
)
if not defined VCVARS if exist "C:\BuildTools2026\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=C:\BuildTools2026\VC\Auxiliary\Build\vcvars64.bat"
)
if not defined VCVARS (
    echo [ERROR] Could not locate Visual Studio x64 build tools ^(vcvars64.bat^).
    exit /b 1
)

call "%VCVARS%" >nul
if errorlevel 1 (
    echo [ERROR] Failed to initialize MSVC x64 environment.
    exit /b 1
)

:have_msvc
if not exist build mkdir build
if not exist dist mkdir dist

rc.exe /nologo /d "BRAND_NAME_STR=\"%BRAND_NAME%\"" /d "BRAND_TITLE_STR=\"%APP_TITLE%\"" /d "BRAND_EXE_STR=\"%APP_EXE%\"" /fo "build\resources.res" "Resources\app.rc"
if errorlevel 1 (
    echo [ERROR] Resource compilation failed.
    exit /b 1
)

cl.exe /nologo /std:c++20 /O2 /MT /EHsc /W4 /DUNICODE /D_UNICODE /DBRAND_NAME_STR="\"%BRAND_NAME%\"" /DBRAND_TITLE_STR="\"%APP_TITLE%\"" /DBRAND_EXE_STR="\"%APP_EXE%\"" /DBRAND_COLOR_HEX="\"%BRAND_COLOR%\"" /Fo"build\main.obj" /c "src\main.cpp"
if errorlevel 1 (
    echo [ERROR] C++ compilation failed.
    exit /b 1
)

link.exe /nologo /SUBSYSTEM:CONSOLE /OPT:REF /OPT:ICF /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'" /OUT:"dist\%APP_EXE%" "build\main.obj" "build\resources.res"
if errorlevel 1 (
    echo [ERROR] Linking failed.
    exit /b 1
)

echo.
echo Built successfully: dist\%APP_EXE%
exit /b 0
