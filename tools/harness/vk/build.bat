@echo off
rem The standalone harness also builds with the VS 2022 x64 developer prompt.
setlocal
set "cppstd=/std:c++23"
if "%VSCMD_ARG_TGT_ARCH%"=="x64" if "%VCToolsVersion:~0,5%"=="14.44" set "cppstd=/std:c++latest"
if "%cppstd%"=="/std:c++23" call "%~dp0..\common\msvc.bat" || exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
if not defined VULKAN_SDK (
	echo VULKAN_SDK is not set: install the Vulkan SDK for glslangValidator
	exit /b 1
)
set "glslang=%VULKAN_SDK%\Bin\glslangValidator.exe"
"%glslang%" -V -S vert -o bin\vs.spv shader.vert >nul || exit /b 1
"%glslang%" -V -S frag -o bin\ps.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_MRT -o bin\ps_mrt.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_SIGNAL -o bin\ps_signal.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_BIAS -o bin\ps_bias.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_DIRECT -o bin\ps_direct.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S frag -DMATERIAL_BRANCH -o bin\ps_branch.spv shader.frag >nul || exit /b 1
"%glslang%" -V -S comp -o bin\cs.spv shader.comp >nul || exit /b 1
"%glslang%" -V -S vert -o bin\efmi_vs.spv efmi.vert >nul || exit /b 1
"%glslang%" -V -S frag -o bin\efmi_ps.spv efmi.frag >nul || exit /b 1
"%glslang%" -V -S vert -o bin\modular_vs.spv modular.vert >nul || exit /b 1
"%glslang%" -V -S vert -o bin\modular_cbsize_vs.spv modular_cbsize.vert >nul || exit /b 1
"%glslang%" -V -S frag -o bin\uniform_ps.spv uniform.frag >nul || exit /b 1
for %%s in (main_v2 main_v4 shadow_v2 material dither_v2) do "%glslang%" -V -S frag -o bin\rabbitfx_%%s.spv rabbitfx\%%s.frag >nul || exit /b 1
cl /nologo %cppstd% /Zc:__cplusplus /O2 /EHsc /W3 /Zi /I..\..\..\Vulkan-Headers\include /Fe:bin\harness.exe /Fo:bin\ /Fd:bin\harness.pdb harness.cpp user32.lib
