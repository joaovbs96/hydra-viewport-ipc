@echo off
rem Required environment: CMAKE_PREFIX_PATH, where the libraries are installed (see README.md).
rem Optional: Python3_ROOT_DIR, the Python that OpenUSD was built with, when CMake cannot find it.
rem Optional: VCVARS (path to vcvars64.bat; default: found with vswhere), CMAKE_BIN (directory of cmake.exe).
if not defined CMAKE_PREFIX_PATH echo CMAKE_PREFIX_PATH is not set: it names the installs of the libraries, see hydra-host\README.md & exit /b 1
if not defined VCVARS for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat`) do set "VCVARS=%%i"
if not defined VCVARS echo vcvars64.bat not found: install Visual Studio with the C++ tools or set VCVARS & exit /b 1
call "%VCVARS%" >nul || exit /b 1
if defined CMAKE_BIN set "PATH=%CMAKE_BIN%;%PATH%"
cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo || exit /b 1
cmake --build "%~dp0build" || exit /b 1
