@echo off
rem Thin bootstrap build and test entry point for Cev (Windows).
rem Build definition lives in compiler\CMakeLists.txt.
setlocal EnableExtensions EnableDelayedExpansion

set "ROOT_DIR=%~dp0"
if "%ROOT_DIR:~-1%"=="\" set "ROOT_DIR=%ROOT_DIR:~0,-1%"
if defined CEV_BUILD_DIR (
    set "BUILD_DIR=%CEV_BUILD_DIR%"
) else (
    set "BUILD_DIR=%ROOT_DIR%\build"
)
if defined CEV_BUILD_TYPE (
    set "CONFIG=%CEV_BUILD_TYPE%"
) else (
    set "CONFIG=Release"
)
set "MIN_CLANG_MAJOR=19"

set "CMD=build"
if /I "%~1"=="build" (
    set "CMD=build"
    shift
) else if /I "%~1"=="test" (
    set "CMD=test"
    shift
) else if /I "%~1"=="clean" (
    set "CMD=clean"
    shift
) else if /I "%~1"=="-h" (
    goto :usage
) else if /I "%~1"=="--help" (
    goto :usage
)

set "EXTRA_ARGS="
:parse_args
if "%~1"=="" goto :args_done
if /I "%~1"=="--debug" (
    set "CONFIG=Debug"
    shift
    goto :parse_args
)
if /I "%~1"=="--release" (
    set "CONFIG=Release"
    shift
    goto :parse_args
)
if /I "%~1"=="-h" goto :usage
if /I "%~1"=="--help" goto :usage
if "%~1"=="--" (
    shift
    goto :collect_extra
)
:collect_extra
if "%~1"=="" goto :args_done
set "EXTRA_ARGS=!EXTRA_ARGS! "%~1""
shift
goto :collect_extra

:args_done
if /I "%CMD%"=="clean" (
    if exist "%BUILD_DIR%" rmdir /S /Q "%BUILD_DIR%"
    echo Removed %BUILD_DIR%
    exit /b 0
)

where cmake >nul 2>nul
if errorlevel 1 (
    echo error: cmake ^(^>= 3.16^) not found in PATH. Install CMake to build cevc. 1>&2
    exit /b 1
)

where clang >nul 2>nul
if errorlevel 1 (
    echo error: clang ^(^>= %MIN_CLANG_MAJOR%^) not found in PATH. Note: Clang/LLVM ^>= %MIN_CLANG_MAJOR% is a runtime dependency of cevc ^(not just a build dependency^), required to compile emitted LLVM IR ^(preserve_nonecc / musttail^) and runtime sources. 1>&2
    exit /b 1
)

set "CLANG_MAJOR="
for /f "usebackq tokens=*" %%L in (`clang --version 2^>nul`) do (
    if not defined CLANG_VER_LINE set "CLANG_VER_LINE=%%L"
)
for /f "tokens=3 delims= " %%V in ("!CLANG_VER_LINE!") do (
    for /f "tokens=1 delims=." %%M in ("%%V") do set "CLANG_MAJOR=%%M"
)
if defined CLANG_MAJOR (
    if !CLANG_MAJOR! LSS %MIN_CLANG_MAJOR% (
        echo error: clang !CLANG_MAJOR! found ^(!CLANG_VER_LINE!^), but Clang/LLVM ^>= %MIN_CLANG_MAJOR% is required. Clang is a runtime dependency of cevc ^(not just a build dependency^) for preserve_nonecc / musttail lowering. 1>&2
        exit /b 1
    )
)

cmake -S "%ROOT_DIR%\compiler" -B "%BUILD_DIR%" -DCMAKE_BUILD_TYPE=%CONFIG%
if errorlevel 1 exit /b %errorlevel%

cmake --build "%BUILD_DIR%" --config %CONFIG% %EXTRA_ARGS%
if errorlevel 1 exit /b %errorlevel%

set "CEVC_BIN="
if exist "%BUILD_DIR%\cevc.exe" set "CEVC_BIN=%BUILD_DIR%\cevc.exe"
if not defined CEVC_BIN if exist "%BUILD_DIR%\%CONFIG%\cevc.exe" set "CEVC_BIN=%BUILD_DIR%\%CONFIG%\cevc.exe"
if not defined CEVC_BIN (
    echo error: expected compiler binary at "%BUILD_DIR%\cevc.exe" or "%BUILD_DIR%\%CONFIG%\cevc.exe" after build. 1>&2
    exit /b 1
)

if /I "%CMD%"=="build" (
    echo Built %CEVC_BIN% ^(%CONFIG%^)
    exit /b 0
)

set "PY="
where python >nul 2>nul && set "PY=python"
if not defined PY (
    where python3 >nul 2>nul && set "PY=python3"
)
if not defined PY (
    echo error: python not found in PATH. Python 3 is required to run the test suites. 1>&2
    exit /b 1
)

pushd "%ROOT_DIR%"
%PY% tests\run_syntax_tests.py "%CEVC_BIN%" || (popd & exit /b 1)
%PY% tests\run_sema_tests.py "%CEVC_BIN%" || (popd & exit /b 1)
%PY% tests\run_runtime_tests.py || (popd & exit /b 1)
%PY% tests\run_e2e_tests.py "%CEVC_BIN%" || (popd & exit /b 1)
popd
exit /b 0

:usage
echo Usage: build.bat [build^|test^|clean] [--debug^|--release] [-- ^<extra cmake build args^>]
echo.
echo Commands:
echo   build   Configure and build cevc into build\ ^(default^)
echo   test    Build cevc and run syntax, sema, runtime, and e2e test suites
echo   clean   Remove the build\ directory
echo.
echo Options:
echo   --debug    Build cevc with Debug configuration
echo   --release  Build cevc with Release configuration ^(default^)
echo   -h, --help Show this help message
exit /b 0
