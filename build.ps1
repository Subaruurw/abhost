# Build ABHost.exe (x64 Release, static CRT) with cl.exe
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$bat = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$sdk = "$root\third_party\vst3sdk"
$hs  = "$sdk\public.sdk\source\vst\hosting"
$srcs = @("$root\src\main.cpp",
  "$hs\module.cpp","$hs\module_win32.cpp","$hs\plugprovider.cpp","$hs\hostclasses.cpp","$hs\processdata.cpp",
  "$hs\parameterchanges.cpp","$hs\eventlist.cpp","$hs\connectionproxy.cpp","$hs\pluginterfacesupport.cpp",
  "$sdk\public.sdk\source\vst\vstinitiids.cpp","$sdk\public.sdk\source\common\commoniids.cpp","$sdk\public.sdk\source\common\commonstringconvert.cpp","$sdk\public.sdk\source\common\threadchecker_win32.cpp",
  "$sdk\public.sdk\source\vst\utility\stringconvert.cpp",
  "$sdk\base\source\baseiids.cpp","$sdk\base\source\fobject.cpp","$sdk\base\source\fstring.cpp","$sdk\base\source\fdebug.cpp",
  "$sdk\base\source\updatehandler.cpp","$sdk\base\thread\source\flock.cpp",
  "$sdk\pluginterfaces\base\coreiids.cpp","$sdk\pluginterfaces\base\funknown.cpp","$sdk\pluginterfaces\base\ustring.cpp",
  "$sdk\pluginterfaces\base\conststringtable.cpp") | Where-Object { Test-Path $_ }
New-Item -ItemType Directory -Force "$root\build\obj" | Out-Null
$args = ($srcs | ForEach-Object { '"' + $_ + '"' }) -join ' '
$cmd = "`"$bat`" >nul && cl /nologo /std:c++17 /O2 /MT /EHsc /utf-8 /DNDEBUG /DRELEASE=1 /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE /wd4996 /wd4244 /wd4267 /I`"$sdk`" /Fo`"$root\build\obj\\`" /Fe`"$root\build\ABHost.exe`" $args /link /SUBSYSTEM:WINDOWS ole32.lib oleaut32.lib user32.lib gdi32.lib comdlg32.lib shell32.lib winmm.lib uuid.lib advapi32.lib shlwapi.lib"
cmd /c $cmd

