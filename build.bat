@echo off
chcp 65001 >nul
REM OpenCV FindImage DLL 构建脚本
REM 使用 VS2022 Build Tools 自带的 CMake

setlocal

REM 定位VS自带CMake
set "VSWHERE=C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo 错误: 未找到 vswhere.exe，请确认已安装 Visual Studio Installer
    exit /b 1
)

for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSINSTALL=%%i"
set "CMAKE_EXE=%VSINSTALL%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"

if not exist "%CMAKE_EXE%" (
    echo 错误: 未找到CMake: %CMAKE_EXE%
    exit /b 1
)

echo ========================================
echo OpenCV FindImage DLL 构建脚本
echo ========================================
echo CMake: %CMAKE_EXE%
echo VS:    %VSINSTALL%
echo.

cd /d "%~dp0"

REM 创建build目录
if not exist build mkdir build
cd build

REM 清理旧缓存
if exist CMakeCache.txt del /q CMakeCache.txt
if exist CMakeFiles rmdir /s /q CMakeFiles 2>nul

echo 配置CMake...
"%CMAKE_EXE%" .. -G "Visual Studio 17 2022" -A x64
if errorlevel 1 (
    echo CMake配置失败
    exit /b 1
)

echo.
echo 编译Release版本...
"%CMAKE_EXE%" --build . --config Release
if errorlevel 1 (
    echo 编译失败
    exit /b 1
)

echo.
echo ========================================
echo 编译成功!
echo ========================================
echo.
echo 输出文件:
echo   DLL: build\bin\Release\opencv_findimage.dll
echo   LIB: build\lib\Release\opencv_findimage.lib
echo   OpenCV运行时: build\bin\Release\opencv_world4100.dll
echo.

cd /d "%~dp0"
endlocal
