# SPDX-License-Identifier: GPL-3.0-only
# Unified Build + C++ Static Analysis (MSVC /analyze + LLVM clang-tidy) + Unit Test Runner + ASan
param(
    [switch]$SkipAsan
)
$ErrorActionPreference = "Stop"

$tesmioDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repDir    = Join-Path $tesmioDir "RepublicMP"
$buildDir  = Join-Path $tesmioDir "build"

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " [1/7] Building TesmioLoader & RepublicMP.dll (build.bat)" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan
& cmd.exe /c "`"$tesmioDir\build.bat`""
if ($LASTEXITCODE -ne 0) {
    Write-Error "build.bat failed with exit code $LASTEXITCODE"
    exit 1
}

# Locate Visual Studio vcvars64.bat
$vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vcvars) -and (Test-Path $vswhere)) {
    $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($inst) {
        $vcvars = Join-Path $inst "VC\Auxiliary\Build\vcvars64.bat"
    }
}

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " [2/7] Compiling & Running Unit Test Suite (republicmp_tests.exe)" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan

# Remove any stale .obj files left from deleted legacy UI/monolith files
Remove-Item -Path (Join-Path $repDir "obj\Release\x64\debug_window.obj") -Force -ErrorAction SilentlyContinue
Remove-Item -Path (Join-Path $repDir "obj\Release\x64\main_menu.obj") -Force -ErrorAction SilentlyContinue
Remove-Item -Path (Join-Path $repDir "obj\Release\x64\two_states.obj") -Force -ErrorAction SilentlyContinue

$testsObjDir = Join-Path $buildDir "tests_obj"
for ($retry = 0; $retry -lt 5; $retry++) {
    try {
        if (Test-Path (Join-Path $buildDir "republicmp_tests.exe")) {
            Remove-Item -Path (Join-Path $buildDir "republicmp_tests.exe") -Force -ErrorAction Stop
        }
        if (Test-Path (Join-Path $buildDir "test_main.obj")) {
            Remove-Item -Path (Join-Path $buildDir "test_main.obj") -Force -ErrorAction Stop
        }
        if (Test-Path $testsObjDir) {
            Get-ChildItem -Path $testsObjDir -Filter "*.obj" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction Stop
        }
        break
    } catch {
        Start-Sleep -Milliseconds 500
    }
}
New-Item -ItemType Directory -Path $testsObjDir -Force | Out-Null

$testPluginsDir = Join-Path $buildDir "test_plugins"
New-Item -ItemType Directory -Path $testPluginsDir -Force | Out-Null

$testCompileCmd = @"
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$tesmioDir"
cl /nologo /O2 /MT /W3 /WX /EHsc /LD /D "_CRT_SECURE_NO_WARNINGS" ^
   /Fo"$testPluginsDir\\" /Fd"$testPluginsDir\\" /Fe"$testPluginsDir\coop_probe.dll" ^
   plugins\test_probes\coop_probe.cpp /link kernel32.lib bcrypt.lib
if errorlevel 1 exit /b 1
cl /nologo /O2 /MT /W3 /WX /EHsc /LD /D "_CRT_SECURE_NO_WARNINGS" ^
   /Fo"$testPluginsDir\\" /Fd"$testPluginsDir\\" /Fe"$testPluginsDir\blackbox_probe.dll" ^
   plugins\test_probes\blackbox_probe.cpp /link kernel32.lib user32.lib advapi32.lib bcrypt.lib
if errorlevel 1 exit /b 1
cd /d "$repDir"
cl /nologo /c /O2 /MT /W3 /EHsc /std:c++20 /utf-8 ^
   /D "NDEBUG" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" /D "NOMINMAX" ^
   /I"..\src" /I"third_party\imgui" /I"third_party\imgui\backends" ^
   /Fo"$testsObjDir\\" ^
   tests\test_harness.cpp ^
   tests\test_core_determinism.cpp ^
   tests\test_two_states_econ.cpp ^
   tests\test_session_saves_settings.cpp ^
   tests\test_lockstep_world_switches.cpp ^
   tests\test_vehicles_and_soft_sync.cpp ^
   tests\test_e2e_tiers_and_stress.cpp ^
   tests\test_audit_and_rco_bugs.cpp ^
   tests\test_lan_transport.cpp ^
   tests\test_chaos_property_fuzz.cpp ^
   tests\test_dll_mod_sync.cpp ^
   tests\test_main.cpp
if errorlevel 1 exit /b 1
link /nologo /LTCG /SUBSYSTEM:CONSOLE /OUT:"$buildDir\republicmp_tests.exe" ^
   "$testsObjDir\*.obj" "$repDir\obj\Release\x64\*.obj" ^
   kernel32.lib user32.lib gdi32.lib ws2_32.lib iphlpapi.lib winhttp.lib winmm.lib d3d11.lib dxgi.lib imm32.lib advapi32.lib shell32.lib bcrypt.lib
"@

$tempBat = Join-Path $buildDir "compile_tests.bat"
Set-Content -Path $tempBat -Value $testCompileCmd -Encoding ASCII
& cmd.exe /c "`"$tempBat`""
if ($LASTEXITCODE -ne 0) {
    Write-Error "Failed to compile republicmp_tests.exe"
    exit 1
}

& "$buildDir\republicmp_tests.exe"
if ($LASTEXITCODE -ne 0) {
    Write-Error "republicmp_tests.exe failed with exit code $LASTEXITCODE"
    exit 1
}

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " [3/7] Running MSVC C++ Static Code Analysis (/analyze)" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan

$analyzeCmd = @"
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$repDir"
cl /nologo /analyze:only /WX /W3 /EHsc /std:c++20 /utf-8 /MT ^
   /D "NDEBUG" /D "_WINDOWS" /D "_USRDLL" /D "_CRT_SECURE_NO_WARNINGS" /D "NOMINMAX" ^
   /wd6320 /wd6255 /wd6258 /wd28159 /wd6101 /wd6322 ^
   /I"..\src" /I"third_party\imgui" /I"third_party\imgui\backends" ^
   core\main.cpp ^
   core\c3d_guards.cpp ^
   core\diag_log.cpp ^
   core\crash_upload.cpp ^
   core\plugin_conflict.cpp ^
   game\save_load.cpp ^
   game\present_hook.cpp ^
   game\imgui_hook.cpp ^
   game\session_patches.cpp ^
   game\input_block.cpp ^
   session\game_speed.cpp ^
   session\sync_check.cpp ^
   session\money.cpp ^
   session\two_states\two_states_core.cpp ^
   session\two_states\two_states_econ.cpp ^
   session\two_states\two_states_sim_hooks.cpp ^
   session\two_states\two_states_research.cpp ^
   session\two_states\two_states_overlay.cpp ^
   session\two_states\two_states_persistence.cpp ^
   session\two_states\two_states_space.cpp ^
   session\achievements.cpp ^
   session\coop_plugin_sync.cpp ^
   session\mod_sync.cpp ^
   session\updater.cpp ^
   session\settings_sync.cpp ^
   session\weather.cpp ^
   session\save_sync.cpp ^
   session\smoke_driver.cpp ^
   session\smoke_chaos_fuzz.cpp ^
   session\smoke_chaos_poison.cpp ^
   session\smoke_scenarios_capture.cpp ^
   session\smoke_scenarios_world.cpp ^
   session\smoke_world_probe.cpp ^
   determinism\state_hash.cpp ^
   determinism\held_frame.cpp ^
   determinism\determinism.cpp ^
   determinism\sim_patches.cpp ^
   determinism\probe_trace.cpp ^
   determinism\probe_watch.cpp ^
   lockstep\commands.cpp ^
   lockstep\purchase.cpp ^
   lockstep\route_tools.cpp ^
   lockstep\world_refs.cpp ^
   lockstep\game_calls.cpp ^
   lockstep\line_accept.cpp ^
   lockstep\vehicle_switches.cpp ^
   lockstep\building_switches.cpp ^
   lockstep\brush_tools.cpp ^
   lockstep\hover_tools.cpp ^
   lockstep\junction_accept.cpp ^
   lockstep\cargo_settings.cpp ^
   lockstep\source_slots.cpp ^
   lockstep\rename.cpp ^
   lockstep\lockstep_net.cpp ^
   world_sync\local_builds.cpp ^
   world_sync\view_list_scope.cpp ^
   world_sync\terrain\terrain_hook.cpp ^
   world_sync\terrain\terrain_sync.cpp ^
   world_sync\buildings\demolish_hook.cpp ^
   world_sync\buildings\placement_collision.cpp ^
   world_sync\buildings\build_sync.cpp ^
   world_sync\citizens\citizen_destinations.cpp ^
   world_sync\vehicles\vehicle_soft_sync.cpp ^
   world_sync\networks\road_sync.cpp ^
   save\save_zip.cpp ^
   save\save_delta.cpp ^
   transport\network.cpp ^
   transport\lan_discovery.cpp ^
   transport\steam_p2p.cpp ^
   ui\native_menu.cpp ^
   ui\ui_log.cpp ^
   ui\debug_log.cpp ^
   ui\sync_block.cpp ^
   ui\ui_common.cpp ^
   tests\test_harness.cpp ^
   tests\test_core_determinism.cpp ^
   tests\test_two_states_econ.cpp ^
   tests\test_session_saves_settings.cpp ^
   tests\test_lockstep_world_switches.cpp ^
   tests\test_vehicles_and_soft_sync.cpp ^
   tests\test_e2e_tiers_and_stress.cpp ^
   tests\test_audit_and_rco_bugs.cpp ^
   tests\test_lan_transport.cpp ^
   tests\test_chaos_property_fuzz.cpp ^
   tests\test_dll_mod_sync.cpp ^
   tests\test_main.cpp
if errorlevel 1 exit /b 1
cl /nologo /analyze:only /WX /W3 /EHsc /MT ^
   /D "NDEBUG" /D "_WINDOWS" /D "_USRDLL" /D "_CRT_SECURE_NO_WARNINGS" /D "NOMINMAX" ^
   /wd28159 ^
   ..\plugins\test_probes\coop_probe.cpp ^
   ..\plugins\test_probes\blackbox_probe.cpp
"@
$analyzeBat = Join-Path $buildDir "run_msvc_analyze.bat"
Set-Content -Path $analyzeBat -Value $analyzeCmd -Encoding ASCII
$prevEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
try {
    $analyzeOut = & cmd.exe /c "`"$analyzeBat`" 2>&1"
    $analyzeExit = $LASTEXITCODE
} finally {
    $ErrorActionPreference = $prevEap
}
$analyzeOut | ForEach-Object { Write-Host $_ }
Remove-Item -Path (Join-Path $repDir "*.nativecodeanalysis.xml"), (Join-Path $repDir "*.tmp") -Force -ErrorAction SilentlyContinue
$warns = $analyzeOut | Where-Object { $_ -match "warning C[0-9]+" }
if ($analyzeExit -ne 0 -or $warns.Count -gt 0) {
    Write-Error "MSVC /analyze failed with exit code $analyzeExit and $($warns.Count) warning(s)"
    exit 1
}
Write-Host "[PASS] MSVC /analyze completed cleanly across all 86 compilation units + 2 test probe DLLs (0 warnings)." -ForegroundColor Green

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " [4/7] Running LLVM clang-tidy Static Analyzer" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan

$clangTidy = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-tidy.exe"
if (-not (Test-Path $clangTidy)) {
    $clangTidy = "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Tools\Llvm\x64\bin\clang-tidy.exe"
}
if (-not (Test-Path $clangTidy)) {
    $found = Get-Command clang-tidy.exe -ErrorAction SilentlyContinue
    if ($found) { $clangTidy = $found.Source }
}

if (Test-Path $clangTidy) {
    $tidyVcvars = $vcvars
    if ($clangTidy -like "*2019*") {
        $vs2019Vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $vs2019Vcvars) { $tidyVcvars = $vs2019Vcvars }
    }
    $tidyStd = if ($clangTidy -like "*2019*") { "-std=c++17" } else { "-std=c++20" }

    $tidyCmd = @"
call "$tidyVcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$repDir"
"$clangTidy" --quiet ^
   core\main.cpp ^
   core\c3d_guards.cpp ^
   core\diag_log.cpp ^
   core\crash_upload.cpp ^
   core\plugin_conflict.cpp ^
   determinism\state_hash.cpp ^
   determinism\determinism.cpp ^
   game\imgui_hook.cpp ^
   lockstep\world_refs.cpp ^
   lockstep\building_switches.cpp ^
   lockstep\commands.cpp ^
   lockstep\rename.cpp ^
   lockstep\lockstep_net.cpp ^
   session\two_states\two_states_core.cpp ^
   session\two_states\two_states_econ.cpp ^
   session\two_states\two_states_sim_hooks.cpp ^
   session\two_states\two_states_research.cpp ^
   session\two_states\two_states_overlay.cpp ^
   session\two_states\two_states_persistence.cpp ^
   session\two_states\two_states_space.cpp ^
   session\achievements.cpp ^
   session\coop_plugin_sync.cpp ^
   session\mod_sync.cpp ^
   session\save_sync.cpp ^
   session\smoke_driver.cpp ^
   session\smoke_chaos_fuzz.cpp ^
   session\smoke_chaos_poison.cpp ^
   session\smoke_scenarios_capture.cpp ^
   session\smoke_scenarios_world.cpp ^
   session\smoke_world_probe.cpp ^
   save\save_zip.cpp ^
   save\save_delta.cpp ^
   transport\network.cpp ^
   transport\lan_discovery.cpp ^
   transport\steam_p2p.cpp ^
   ui\native_menu.cpp ^
   ui\sync_block.cpp ^
   ui\ui_common.cpp ^
   world_sync\networks\road_sync.cpp ^
   tests\test_harness.cpp ^
   tests\test_core_determinism.cpp ^
   tests\test_two_states_econ.cpp ^
   tests\test_session_saves_settings.cpp ^
   tests\test_lockstep_world_switches.cpp ^
   tests\test_vehicles_and_soft_sync.cpp ^
   tests\test_e2e_tiers_and_stress.cpp ^
   tests\test_audit_and_rco_bugs.cpp ^
   tests\test_lan_transport.cpp ^
   tests\test_chaos_property_fuzz.cpp ^
   tests\test_dll_mod_sync.cpp ^
   tests\test_main.cpp ^
   -- $tidyStd -fms-extensions -fms-compatibility -D_MT -DNDEBUG -D_WINDOWS -D_USRDLL -D_CRT_SECURE_NO_WARNINGS -DNOMINMAX -Wno-microsoft-include -Wno-pragma-pack -I..\src -Ithird_party\imgui -Ithird_party\imgui\backends
"@
    $tidyBat = Join-Path $buildDir "run_clang_tidy.bat"
    Set-Content -Path $tidyBat -Value $tidyCmd -Encoding ASCII
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $tidyOut = & cmd.exe /c "`"$tidyBat`" 2>&1"
        $tidyExit = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    $tidyOut | ForEach-Object { Write-Host $_ }
    if ($tidyExit -ne 0) {
        Write-Error "clang-tidy failed with exit code $tidyExit"
        exit 1
    }
    Write-Host "[PASS] LLVM clang-tidy completed cleanly." -ForegroundColor Green
} else {
    Write-Warning "clang-tidy.exe not found on PATH; skipped step 4."
}

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " [5/7] Running ub-mode Clean Code Gate (Crapper + Dryer + Dead Code)" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan

$env:PYTHONUTF8 = "1"
& python "$tesmioDir\ub_check.py" --root "$repDir" --dry-threshold 0.80 --max-dups 0 --max-cc 60
if ($LASTEXITCODE -ne 0) {
    Write-Error "ub-mode Clean Code Gate failed with exit code $LASTEXITCODE"
    exit 1
}
Write-Host "[PASS] ub-mode Clean Code Gate completed cleanly." -ForegroundColor Green

Write-Host "================================================================" -ForegroundColor Cyan
Write-Host " [6/7] Verifying Binary, IAT, Hook & Register Contracts + Live Smoke Self-Test" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan

$contractArgs = @("$tesmioDir\verify_binary_contracts.py", "--self-test")
$repoRoot = Split-Path -Parent $tesmioDir
$exeCandidates = @(@(
    $env:SOVIET64_EXE,
    "C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\SOVIET64.exe",
    (Join-Path $repoRoot "local\test-host\SOVIET64.exe"),
    (Join-Path $repoRoot "local\test-client\SOVIET64.exe")
) | Where-Object { $_ -and (Test-Path $_) })
if ($exeCandidates.Count -gt 0) {
    $contractArgs += @("--exe", $exeCandidates[0], "--require-exe")
    Write-Host "[INFO] Found SOVIET64.exe ($($exeCandidates[0])) -> enabling --require-exe." -ForegroundColor Gray
}
& python @contractArgs
if ($LASTEXITCODE -ne 0) {
    Write-Error "Binary contract verification failed with exit code $LASTEXITCODE"
    exit 1
}
& python "$tesmioDir\run_live_smoke.py" --self-test
if ($LASTEXITCODE -ne 0) {
    Write-Error "run_live_smoke.py --self-test failed with exit code $LASTEXITCODE"
    exit 1
}
& powershell -NoProfile -ExecutionPolicy Bypass -File "$tesmioDir\stage_frontline_test.ps1" -Action Status -RequireClean
if ($LASTEXITCODE -ne 0) {
    Write-Error "stage_frontline_test.ps1 -Action Status -RequireClean failed with exit code $LASTEXITCODE"
    exit 1
}
Write-Host "[PASS] Binary contracts, live smoke harness self-test & Frontline clean-status gate completed cleanly." -ForegroundColor Green

if (-not $SkipAsan) {
    Write-Host "================================================================" -ForegroundColor Cyan
    Write-Host " [7/7] Compiling & Running ASan Test Suite (republicmp_tests_asan.exe)" -ForegroundColor Cyan
    Write-Host "================================================================" -ForegroundColor Cyan

    $asanObjDir = Join-Path $buildDir "tests_asan_obj"
    $asanExe = Join-Path $buildDir "republicmp_tests_asan.exe"
    for ($retry = 0; $retry -lt 5; $retry++) {
        try {
            if (Test-Path $asanExe) {
                Remove-Item -Path $asanExe -Force -ErrorAction Stop
            }
            if (Test-Path $asanObjDir) {
                Get-ChildItem -Path $asanObjDir -Filter "*.obj" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction Stop
            }
            break
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    New-Item -ItemType Directory -Path $asanObjDir -Force | Out-Null

    $asanCompileCmd = @"
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$repDir"
cl /nologo /c /fsanitize=address /Zi /Od /MD /W3 /EHsc /std:c++20 /utf-8 ^
   /D "NDEBUG" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" /D "NOMINMAX" ^
   /I"..\src" /I"third_party\imgui" /I"third_party\imgui\backends" ^
   /Fo"$asanObjDir\\" ^
   /Fd"$asanObjDir\\vc140.pdb" ^
   core\main.cpp ^
   core\c3d_guards.cpp ^
   core\diag_log.cpp ^
   core\crash_upload.cpp ^
   core\plugin_conflict.cpp ^
   game\save_load.cpp ^
   game\present_hook.cpp ^
   game\imgui_hook.cpp ^
   game\session_patches.cpp ^
   game\input_block.cpp ^
   session\game_speed.cpp ^
   session\sync_check.cpp ^
   session\money.cpp ^
   session\two_states\two_states_core.cpp ^
   session\two_states\two_states_econ.cpp ^
   session\two_states\two_states_sim_hooks.cpp ^
   session\two_states\two_states_research.cpp ^
   session\two_states\two_states_overlay.cpp ^
   session\two_states\two_states_persistence.cpp ^
   session\two_states\two_states_space.cpp ^
   session\achievements.cpp ^
   session\coop_plugin_sync.cpp ^
   session\mod_sync.cpp ^
   session\updater.cpp ^
   session\settings_sync.cpp ^
   session\weather.cpp ^
   session\save_sync.cpp ^
   session\smoke_driver.cpp ^
   session\smoke_chaos_fuzz.cpp ^
   session\smoke_chaos_poison.cpp ^
   session\smoke_scenarios_capture.cpp ^
   session\smoke_scenarios_world.cpp ^
   session\smoke_world_probe.cpp ^
   determinism\state_hash.cpp ^
   determinism\held_frame.cpp ^
   determinism\determinism.cpp ^
   determinism\sim_patches.cpp ^
   determinism\probe_trace.cpp ^
   determinism\probe_watch.cpp ^
   lockstep\commands.cpp ^
   lockstep\purchase.cpp ^
   lockstep\route_tools.cpp ^
   lockstep\world_refs.cpp ^
   lockstep\game_calls.cpp ^
   lockstep\line_accept.cpp ^
   lockstep\vehicle_switches.cpp ^
   lockstep\building_switches.cpp ^
   lockstep\brush_tools.cpp ^
   lockstep\hover_tools.cpp ^
   lockstep\junction_accept.cpp ^
   lockstep\cargo_settings.cpp ^
   lockstep\source_slots.cpp ^
   lockstep\rename.cpp ^
   lockstep\lockstep_net.cpp ^
   world_sync\local_builds.cpp ^
   world_sync\view_list_scope.cpp ^
   world_sync\terrain\terrain_hook.cpp ^
   world_sync\terrain\terrain_sync.cpp ^
   world_sync\buildings\demolish_hook.cpp ^
   world_sync\buildings\placement_collision.cpp ^
   world_sync\buildings\build_sync.cpp ^
   world_sync\citizens\citizen_destinations.cpp ^
   world_sync\vehicles\vehicle_soft_sync.cpp ^
   world_sync\networks\road_sync.cpp ^
   save\save_zip.cpp ^
   save\save_delta.cpp ^
   transport\network.cpp ^
   transport\lan_discovery.cpp ^
   transport\steam_p2p.cpp ^
   ui\native_menu.cpp ^
   ui\ui_log.cpp ^
   ui\debug_log.cpp ^
   ui\sync_block.cpp ^
   ui\ui_common.cpp ^
   tests\test_harness.cpp ^
   tests\test_core_determinism.cpp ^
   tests\test_two_states_econ.cpp ^
   tests\test_session_saves_settings.cpp ^
   tests\test_lockstep_world_switches.cpp ^
   tests\test_vehicles_and_soft_sync.cpp ^
   tests\test_e2e_tiers_and_stress.cpp ^
   tests\test_audit_and_rco_bugs.cpp ^
   tests\test_lan_transport.cpp ^
   tests\test_chaos_property_fuzz.cpp ^
   tests\test_dll_mod_sync.cpp ^
   tests\test_main.cpp
if errorlevel 1 exit /b 1
cl /nologo /c /fsanitize=address /Zi /Od /MD /W0 /EHsc /std:c++20 /utf-8 ^
   /D "NDEBUG" /D "_WINDOWS" /D "_CRT_SECURE_NO_WARNINGS" /D "NOMINMAX" ^
   /I"third_party\imgui" /I"third_party\imgui\backends" ^
   /Fo"$asanObjDir\\" ^
   /Fd"$asanObjDir\\vc140.pdb" ^
   third_party\imgui\imgui.cpp ^
   third_party\imgui\imgui_draw.cpp ^
   third_party\imgui\imgui_tables.cpp ^
   third_party\imgui\imgui_widgets.cpp ^
   third_party\imgui\backends\imgui_impl_win32.cpp ^
   third_party\imgui\backends\imgui_impl_dx11.cpp
if errorlevel 1 exit /b 1
cl /nologo /c /fsanitize=address /Zi /Od /MD /W0 /TC /utf-8 ^
   /D "NDEBUG" /D "_CRT_SECURE_NO_WARNINGS" ^
   /Fo"$asanObjDir\\" ^
   /Fd"$asanObjDir\\vc140.pdb" ^
   third_party\miniz\miniz.c ^
   third_party\miniz\miniz_tdef.c ^
   third_party\miniz\miniz_tinfl.c ^
   third_party\miniz\miniz_zip.c
if errorlevel 1 exit /b 1
link /nologo /DEBUG /INCREMENTAL:NO /SUBSYSTEM:CONSOLE /OUT:"$asanExe" ^
   "$asanObjDir\*.obj" ^
   kernel32.lib user32.lib gdi32.lib ws2_32.lib iphlpapi.lib winhttp.lib winmm.lib d3d11.lib dxgi.lib imm32.lib advapi32.lib shell32.lib bcrypt.lib
if errorlevel 1 exit /b 1
copy /Y "%VCToolsInstallDir%bin\Hostx64\x64\clang_rt.asan_dynamic-x86_64.dll" "$buildDir\clang_rt.asan_dynamic-x86_64.dll" >nul
"@
    $asanBat = Join-Path $buildDir "compile_tests_asan.bat"
    Set-Content -Path $asanBat -Value $asanCompileCmd -Encoding ASCII
    & cmd.exe /c "`"$asanBat`""
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Failed to compile republicmp_tests_asan.exe"
        exit 1
    }

    $env:ASAN_OPTIONS = "handle_segv=0:allow_user_segv_handler=1:halt_on_error=1:abort_on_error=0:check_initialization_order=1"
    & $asanExe
    if ($LASTEXITCODE -ne 0) {
        Write-Error "republicmp_tests_asan.exe failed with exit code $LASTEXITCODE"
        exit 1
    }
    Write-Host "[PASS] ASan Test Suite + Win32 Handle/Heap gates passed cleanly." -ForegroundColor Green
} else {
    Write-Host "[SKIP] ASan Test Suite skipped (-SkipAsan)." -ForegroundColor Yellow
}

Write-Host "================================================================" -ForegroundColor Green
Write-Host " ALL CHECKS PASSED (Build + Unit Tests + MSVC /analyze + clang-tidy + ub-mode + Binary Contracts + ASan)" -ForegroundColor Green
Write-Host "================================================================" -ForegroundColor Green
exit 0
