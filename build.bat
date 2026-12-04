@echo off
setlocal
pushd "%~dp0" || exit /b 1

if not "%~2"=="" goto usage
if /i "%~1"=="Release" goto release
if not "%~1"=="" if /i not "%~1"=="Debug" goto usage

if not defined RADLINK_EXE for %%I in (radlink.exe) do set "RADLINK_EXE=%%~$PATH:I"
if not defined RADLINK_EXE set "RADLINK_EXE=D:\code\raddebugger\radlink.exe"
if not exist "%RADLINK_EXE%" (
    echo Set RADLINK_EXE to the path of radlink.exe. 1>&2
    popd
    exit /b 1
)
for %%I in ("%RADLINK_EXE%") do (
    set "rad_mcp_link_search="-B%%~dpI.""
    set "rad_mcp_link_name=%%~nxI"
)
set "rad_mcp_compile_flags=-O0"
set "rad_mcp_link_options="
set "rad_mcp_output=build"
goto build

:release
set "rad_mcp_link_search="
set "rad_mcp_link_name=link"
set "rad_mcp_compile_flags=-O2 -DNDEBUG"
set "rad_mcp_link_options=-Xlinker /INCREMENTAL:NO -Xlinker /OPT:REF -Xlinker /OPT:ICF"
set "rad_mcp_output=build\release"

:build
if not exist "%rad_mcp_output%" mkdir "%rad_mcp_output%"
clang -std=c23 %rad_mcp_compile_flags% -g -gcodeview -Wall -Wextra -Werror ^
    %rad_mcp_link_search% "-fuse-ld=%rad_mcp_link_name%" ^
    -Ithird_party\yyjson -Isrc ^
    src\main.c src\mcp.c src\rad\session.c src\rad\reply.c src\platform\win32.c ^
    third_party\yyjson\yyjson.c -Xlinker /DEFAULTLIB:Iphlpapi.lib -Xlinker /DEFAULTLIB:Ws2_32.lib ^
    -Xlinker /SUBSYSTEM:CONSOLE -Xlinker /DEBUG:FULL ^
    %rad_mcp_link_options% -o "%rad_mcp_output%\raddbg-mcp.exe"
set "rad_mcp_build_exit=%errorlevel%"
popd
exit /b %rad_mcp_build_exit%

:usage
echo Usage: build.bat [Debug^|Release] 1>&2
popd
exit /b 2
