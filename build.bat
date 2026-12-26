@echo off
rem Thin bootstrap build and test entry point for Cev (Windows).
rem Build definition lives in CMakeLists.txt at the repository root.
setlocal EnableExtensions EnableDelayedExpansion

for %%I in ("%~dp0.") do set "ROOT_DIR=%%~fI"
call :strip_trailing_slash ROOT_DIR

if defined CEV_BUILD_DIR (
    set "RAW_BUILD_DIR=%CEV_BUILD_DIR%"
) else (
    set "RAW_BUILD_DIR=%ROOT_DIR%\build"
)
if defined CEV_BUILD_TYPE (
    set "CONFIG=%CEV_BUILD_TYPE%"
) else (
    set "CONFIG=Release"
)
set "MIN_CLANG_MAJOR=19"
set "MARKER_NAME=.cev-build-dir"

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
if "!RAW_BUILD_DIR!"=="" (
    echo error: CEV_BUILD_DIR must not be empty. 1>&2
    exit /b 1
)
for %%I in ("!RAW_BUILD_DIR!") do set "BUILD_DIR=%%~fI"
call :strip_trailing_slash BUILD_DIR

call :check_safe_build_dir
if errorlevel 1 exit /b 1

if /I "%CMD%"=="clean" goto :do_clean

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

if not exist "!BUILD_DIR!" goto :create_build_dir
if not exist "!BUILD_DIR!\*" (
    echo error: build path exists and is not a directory: "!BUILD_DIR!". 1>&2
    exit /b 1
)
set "HAS_ENTRIES="
for /f "delims=" %%E in ('dir /B /A "!BUILD_DIR!" 2^>nul') do set "HAS_ENTRIES=1"
if not defined HAS_ENTRIES goto :write_marker_now
call :check_authorized_dir
if errorlevel 1 (
    echo error: refusing to build into non-empty directory "!BUILD_DIR!" without valid !MARKER_NAME! for "!ROOT_DIR!". 1>&2
    exit /b 1
)
goto :write_marker_now

:create_build_dir
mkdir "!BUILD_DIR!"
if errorlevel 1 exit /b 1

:write_marker_now
if exist "!BUILD_DIR!\!MARKER_NAME!" (
    for %%I in ("!BUILD_DIR!\!MARKER_NAME!") do set "_WMATTR=%%~aI"
    if not "!_WMATTR:l=!"=="!_WMATTR!" (
        echo error: refusing to overwrite symlink marker "!BUILD_DIR!\!MARKER_NAME!". 1>&2
        exit /b 1
    )
    if not "!_WMATTR:d=!"=="!_WMATTR!" (
        echo error: refusing to overwrite directory marker "!BUILD_DIR!\!MARKER_NAME!". 1>&2
        exit /b 1
    )
)
set "_TMP_MARKER=!BUILD_DIR!\!MARKER_NAME!.tmp.!RANDOM!"
if exist "!_TMP_MARKER!" (
    echo error: refusing to overwrite existing temporary marker "!_TMP_MARKER!". 1>&2
    exit /b 1
)
(
    echo cev-build-dir-v1
    echo source_root=!ROOT_DIR!
) > "!_TMP_MARKER!"
if errorlevel 1 (
    echo error: failed to write "!_TMP_MARKER!". 1>&2
    exit /b 1
)
move /Y "!_TMP_MARKER!" "!BUILD_DIR!\!MARKER_NAME!" >nul
if errorlevel 1 (
    del /F /Q "!_TMP_MARKER!" >nul 2>nul
    echo error: failed to install "!BUILD_DIR!\!MARKER_NAME!". 1>&2
    exit /b 1
)

cmake -S "%ROOT_DIR%" -B "!BUILD_DIR!" -DCMAKE_BUILD_TYPE=%CONFIG%
if errorlevel 1 exit /b %errorlevel%

cmake --build "!BUILD_DIR!" --config %CONFIG% %EXTRA_ARGS%
if errorlevel 1 exit /b %errorlevel%

set "CEVC_BIN="
if exist "!BUILD_DIR!\cevc.exe" set "CEVC_BIN=!BUILD_DIR!\cevc.exe"
if not defined CEVC_BIN if exist "!BUILD_DIR!\%CONFIG%\cevc.exe" set "CEVC_BIN=!BUILD_DIR!\%CONFIG%\cevc.exe"
if not defined CEVC_BIN (
    echo error: expected compiler binary at "!BUILD_DIR!\cevc.exe" or "!BUILD_DIR!\%CONFIG%\cevc.exe" after build. 1>&2
    exit /b 1
)

if /I "%CMD%"=="build" (
    echo Built !CEVC_BIN! ^(%CONFIG%^)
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
%PY% tests\check_rt_abi.py || (popd & exit /b 1)
%PY% tests\run_syntax_tests.py "!CEVC_BIN!" || (popd & exit /b 1)
%PY% tests\run_sema_tests.py "!CEVC_BIN!" || (popd & exit /b 1)
%PY% tests\run_ir_lint.py "!CEVC_BIN!" || (popd & exit /b 1)
%PY% tests\run_runtime_tests.py || (popd & exit /b 1)
%PY% tests\run_e2e_tests.py "!CEVC_BIN!" || (popd & exit /b 1)
popd
exit /b 0

:do_clean
if not exist "!BUILD_DIR!" (
    echo Nothing to clean ^(!BUILD_DIR! does not exist^)
    exit /b 0
)
if not exist "!BUILD_DIR!\*" (
    echo error: refusing to clean non-directory path "!BUILD_DIR!". 1>&2
    exit /b 1
)
call :check_authorized_dir
if errorlevel 1 (
    echo error: refusing to remove "!BUILD_DIR!": missing valid !MARKER_NAME! for "!ROOT_DIR!". 1>&2
    exit /b 1
)
rmdir /S /Q "!BUILD_DIR!"
if errorlevel 1 exit /b 1
echo Removed !BUILD_DIR!
exit /b 0

:strip_trailing_slash
set "_V=!%~1!"
:strip_loop
if "!_V:~-1!"=="\" (
    if not "!_V:~2!"=="" (
        set "_V=!_V:~0,-1!"
        goto :strip_loop
    )
)
set "%~1=!_V!"
exit /b 0

:check_safe_build_dir
rem Reject drive roots (e.g. C:\ or C:) and bare UNC roots
if "!BUILD_DIR:~2!"=="" (
    echo error: refusing to use drive root "!BUILD_DIR!" as build directory. 1>&2
    exit /b 1
)
if "!BUILD_DIR:~2!"=="\" (
    echo error: refusing to use drive root "!BUILD_DIR!" as build directory. 1>&2
    exit /b 1
)
rem Reject symlink / junction reparse point
if exist "!BUILD_DIR!" (
    for %%I in ("!BUILD_DIR!") do set "_ATTR=%%~aI"
    if not "!_ATTR:l=!"=="!_ATTR!" (
        echo error: refusing to use symlink or junction as build directory: "!BUILD_DIR!". 1>&2
        exit /b 1
    )
)
if defined USERPROFILE (
    for %%I in ("%USERPROFILE%") do set "_HOME=%%~fI"
    call :strip_trailing_slash _HOME
    if /I "!BUILD_DIR!"=="!_HOME!" (
        echo error: refusing to use USERPROFILE "!_HOME!" as build directory. 1>&2
        exit /b 1
    )
)
if /I "!BUILD_DIR!"=="!ROOT_DIR!" (
    echo error: refusing to use repository root "!ROOT_DIR!" as build directory. 1>&2
    exit /b 1
)
rem Reject any ancestor directory of ROOT_DIR
set "_CUR=!ROOT_DIR!"
:ancestor_loop
for %%I in ("!_CUR!\..") do set "_PAR=%%~fI"
call :strip_trailing_slash _PAR
if /I "!_PAR!"=="!_CUR!" goto :ancestor_done
if /I "!BUILD_DIR!"=="!_PAR!" (
    echo error: refusing to use ancestor of repository root ^("!_PAR!"^) as build directory. 1>&2
    exit /b 1
)
set "_CUR=!_PAR!"
goto :ancestor_loop
:ancestor_done
exit /b 0

:check_authorized_dir
rem 1. Valid .cev-build-dir marker bound to this ROOT_DIR
if exist "!BUILD_DIR!\!MARKER_NAME!" (
    for %%I in ("!BUILD_DIR!\!MARKER_NAME!") do set "_MATTR=%%~aI"
    if "!_MATTR:l=!"=="!_MATTR!" (
        set "_M1="
        set "_M2="
        set "_MI=0"
        for /f "usebackq delims=" %%L in ("!BUILD_DIR!\!MARKER_NAME!") do (
            set /a _MI+=1
            if !_MI! EQU 1 set "_M1=%%L"
            if !_MI! EQU 2 set "_M2=%%L"
        )
        if "!_M1!"=="cev-build-dir-v1" (
            if /I "!_M2!"=="source_root=!ROOT_DIR!" exit /b 0
        )
    )
)
rem 2. Legacy default <ROOT_DIR>\build with non-symlink CMakeCache.txt pointing to this repo
set "_DEF_BUILD=!ROOT_DIR!\build"
if /I "!BUILD_DIR!"=="!_DEF_BUILD!" (
    if exist "!BUILD_DIR!\CMakeCache.txt" (
        for %%I in ("!BUILD_DIR!\CMakeCache.txt") do set "_CATTR=%%~aI"
        if "!_CATTR:l=!"=="!_CATTR!" (
            set "_ROOT_FWD=!ROOT_DIR:\=/!"
            findstr /I /X /C:"CMAKE_HOME_DIRECTORY:INTERNAL=!_ROOT_FWD!" "!BUILD_DIR!\CMakeCache.txt" >nul 2>nul
            if not errorlevel 1 exit /b 0
            findstr /I /X /C:"CMAKE_HOME_DIRECTORY:INTERNAL=!_ROOT_FWD!/compiler" "!BUILD_DIR!\CMakeCache.txt" >nul 2>nul
            if not errorlevel 1 exit /b 0
        )
    )
)
exit /b 1

:usage
echo Usage: build.bat [build^|test^|clean] [--debug^|--release] [-- ^<extra cmake build args^>]
echo.
echo Commands:
echo   build   Configure and build cevc into build\ ^(default^)
echo   test    Build cevc and run syntax, sema, runtime, and e2e test suites
echo   clean   Remove the build\ directory ^(requires valid .cev-build-dir marker^)
echo.
echo Options:
echo   --debug    Build cevc with Debug configuration
echo   --release  Build cevc with Release configuration ^(default^)
echo   -h, --help Show this help message
exit /b 0
