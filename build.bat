@echo off
set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
rem Any other Visual Studio with the x64 C++ tools, found by the installer's vswhere.
if not exist "%VCVARS%" for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
cd /d "%~dp0"
rem pure.h's rules first: a failing check stops the build.
cl /nologo /std:c++17 /O2 /EHsc /W4 selftest.cpp /Fe:selftest.exe || exit /b 1
"%~dp0selftest.exe" || exit /b 1
rem MinHook (third-party) at its own warning level; the bridge at /W4.
cl /nologo /c /O2 /W1 /I minhook\include minhook\src\buffer.c minhook\src\hook.c minhook\src\trampoline.c minhook\src\hde\hde64.c || exit /b 1
rem The motion vector rebuild shader (mvfix.cpp), DXBC for D3D11 and D3D12.
fxc /nologo /T cs_5_0 /E main /O3 /Vn kMvRebuildCs /Fh mvrebuild_cs.h mvrebuild.hlsl >nul || exit /b 1
rem The same with the late depth (LateDepth), D3D11's.
fxc /nologo /T cs_5_0 /E main /O3 /D LATE_DEPTH=1 /Vn kMvRebuildLateCs /Fh mvrebuild_late_cs.h mvrebuild.hlsl >nul || exit /b 1
rem Hudless's linear -> sRGB encode (hudless.cpp), DXBC for D3D11.
fxc /nologo /T cs_5_0 /E main /O3 /Vn kSrgbEncodeCs /Fh srgbencode_cs.h srgbencode.hlsl >nul || exit /b 1
rem ObjectMotion as boxes, after the rebuild (mvfix.cpp; unity.cpp), DXBC for D3D11.
fxc /nologo /T cs_5_0 /E main /O3 /Vn kBoxMotionCs /Fh boxmotion_cs.h boxmotion.hlsl >nul || exit /b 1
rem The scene's alpha put back after the upscaler (alpha.cpp), DXBC for D3D11.
fxc /nologo /T cs_5_0 /E main /O3 /Vn kRestoreAlphaCs /Fh restorealpha_cs.h restorealpha.hlsl >nul || exit /b 1
rc /nologo /fo UnityUpscalerBridge.res UnityUpscalerBridge.rc || exit /b 1
cl /nologo /std:c++17 /O2 /EHsc /W4 /LD /I minhook\include main.cpp runtime.cpp ngx.cpp textures.cpp ngx_vk.cpp reflex.cpp hudless.cpp hdrp.cpp unity.cpp ppv2.cpp ppv1.cpp builtin_taa.cpp urp10.cpp kuro.cpp alpha.cpp urp.cpp waaagh.cpp scs.cpp optiscaler.cpp mvfix.cpp instancemv.cpp buffer.obj hook.obj trampoline.obj hde64.obj UnityUpscalerBridge.res /Fe:UnityUpscalerBridge.asi /link advapi32.lib version.lib /MAP:UnityUpscalerBridge.map || exit /b 1
