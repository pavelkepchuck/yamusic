@echo off
setlocal
where cmake >nul 2>nul || (echo [ERROR] CMake not found. Install Visual Studio 2022 C++ tools and CMake.& exit /b 1)
if not exist build mkdir build
cmake -S . -B build -A Win32 -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 exit /b 1
cmake --build build --config Release --parallel
if errorlevel 1 exit /b 1
echo.
echo Build finished. Look in build\Release\
echo   ninov_music.asi
echo   ninov_music.dll
endlocal
