@echo off
rem Both Vulkan harnesses also build in the VS 2022 17.14 x64 developer prompt.
set "vk_cppstd=/std:c++23"
if /i "%VSCMD_ARG_TGT_ARCH%"=="x64" if "%VCToolsVersion:~0,5%"=="14.44" (
    set "vk_cppstd=/std:c++latest"
    exit /b 0
)
call "%~dp0..\common\msvc.bat"
exit /b %errorlevel%
