# SPDX-License-Identifier: GPL-3.0-only
# Reversible, marker-tracked staging helper for Frontline 0.6.3 (Workshop 3835680832)
# targeting isolated Co-op testbeds (local\test-host & local\test-client).
#
# SAFETY INVARIANTS:
# 1. Refuses to install into the live Steam game root (common\SovietRepublic).
# 2. Never touches dinput8.dll, tesmioloader.dll, tesmioloader.ini, RepublicMP.dll,
#    or Steam Workshop 3823543010 / 3834234182; verifies SHA-256 hashes before and after.
# 3. Aware that local\test-*\media_soviet\{resources,vehicles,airplanes,helicopters} are
#    NTFS Junctions into Steam common\SovietRepublic\media_soviet\*:
#    - Deduplicates shared junction generation during Install.
#    - Creates a marker-tracked NTFS Junction at <gameDir>\..\..\workshop\content\784150 ->
#      Steam workshop\content\784150 so frontline.dll & generated scripts resolve
#      ../../workshop/content/784150/<id>/... meshes/textures from isolated testbeds,
#      and unlinks ONLY the junction via single-arg [IO.Directory]::Delete() on Clean.
#    - Stamps .frontline-owned markers on all staged folders/files.
#    - Clean deletes ONLY marker-owned frontline_* / srwar_fl_* / SRWar / SRWar.log /
#      FrontlineLoader / 9100000001 / 9100000002 artifacts from test-host, test-client,
#      and Steam media_soviet\*, never touching stock game files or unlinking media_soviet junctions.
param(
    [ValidateSet('Install', 'Clean', 'Status')]
    [string]$Action = 'Status',

    [string[]]$GameDir,

    [string]$FrontlineItemDir,

    [string]$WorkshopDir,

    [ValidateSet('Direct', 'SML', 'Plugins')]
    [string]$PluginLayout = 'Direct',

    [switch]$MutateClientIni,

    [switch]$RequireClean,

    [switch]$RequireInstalled
)

$ErrorActionPreference = 'Stop'

$tesmioDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot  = Split-Path -Parent $tesmioDir

$defaultHostDir   = Join-Path $repoRoot 'local\test-host'
$defaultClientDir = Join-Path $repoRoot 'local\test-client'

$kResourceOwnedMarker = 'FrontlineResources.icons.frontline-owned'
$kResourceOwnedFiles  = @(
    'frontline_equipment.png',
    'frontline_ammo_light.png',
    'frontline_ammo_heavy.png',
    'frontline_steel_composite.png',
    'frontline_steel_composite.nmf',
    'frontline_steel_composite.mtl',
    'frontline_steel_composite.dds',
    'frontline_armour_composite.png',
    'FrontlineResources.icons.frontline-owned'
)

function Get-SteamLibraryRoots {
    $roots = New-Object Collections.Generic.List[string]
    $candidates = @(
        (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath,
        (Get-ItemProperty 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam' -ErrorAction SilentlyContinue).InstallPath,
        'C:\Program Files (x86)\Steam'
    )
    foreach ($src in $candidates) {
        if (-not $src -or -not (Test-Path -LiteralPath $src -PathType Container)) { continue }
        $full = [IO.Path]::GetFullPath($src)
        if ($roots -notcontains $full) { $roots.Add($full) }
        $vdf = Join-Path $full 'steamapps\libraryfolders.vdf'
        if (Test-Path -LiteralPath $vdf -PathType Leaf) {
            $txt = [IO.File]::ReadAllText($vdf)
            foreach ($m in [regex]::Matches($txt, '"(?:path|\d+)"\s+"([^"]+)"')) {
                $lib = $m.Groups[1].Value.Replace('\\', '\')
                if ($lib -match '^[A-Za-z]:[\\/]' -and (Test-Path -LiteralPath $lib -PathType Container)) {
                    $libFull = [IO.Path]::GetFullPath($lib)
                    if ($roots -notcontains $libFull) { $roots.Add($libFull) }
                }
            }
        }
    }
    return $roots.ToArray()
}

function Resolve-SteamGameRoot {
    foreach ($lib in (Get-SteamLibraryRoots)) {
        $cand = Join-Path $lib 'steamapps\common\SovietRepublic'
        if (Test-Path -LiteralPath (Join-Path $cand 'SOVIET64.exe') -PathType Leaf) {
            return [IO.Path]::GetFullPath($cand)
        }
    }
    $fallback = 'C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic'
    if (Test-Path -LiteralPath $fallback -PathType Container) {
        return [IO.Path]::GetFullPath($fallback)
    }
    return $null
}

function Resolve-WorkshopRoot([string]$ExplicitWorkshopDir) {
    if ($ExplicitWorkshopDir) {
        if (-not (Test-Path -LiteralPath $ExplicitWorkshopDir -PathType Container)) {
            throw "WorkshopDir not found: $ExplicitWorkshopDir"
        }
        return [IO.Path]::GetFullPath($ExplicitWorkshopDir)
    }
    foreach ($lib in (Get-SteamLibraryRoots)) {
        $cand = Join-Path $lib 'steamapps\workshop\content\784150'
        if (Test-Path -LiteralPath (Join-Path $cand '3835680832') -PathType Container) {
            return [IO.Path]::GetFullPath($cand)
        }
    }
    foreach ($lib in (Get-SteamLibraryRoots)) {
        $cand = Join-Path $lib 'steamapps\workshop\content\784150'
        if (Test-Path -LiteralPath $cand -PathType Container) {
            return [IO.Path]::GetFullPath($cand)
        }
    }
    throw 'Steam Workshop folder content\784150 not found; pass -WorkshopDir.'
}

function Resolve-FrontlinePackageDir([string]$ExplicitItemDir, [string]$ResolvedWorkshopRoot) {
    if ($ExplicitItemDir) {
        if (-not (Test-Path -LiteralPath (Join-Path $ExplicitItemDir 'plugins\frontline.dll') -PathType Leaf)) {
            throw "Frontline package incomplete at: $ExplicitItemDir"
        }
        return [IO.Path]::GetFullPath($ExplicitItemDir)
    }
    $cand = Join-Path $ResolvedWorkshopRoot '3835680832'
    if (-not (Test-Path -LiteralPath (Join-Path $cand 'plugins\frontline.dll') -PathType Leaf)) {
        throw "Frontline 0.6.3 (3835680832) not found at: $cand"
    }
    return [IO.Path]::GetFullPath($cand)
}

function Get-ResolvedPhysicalDirectory([string]$DirPath) {
    if (-not (Test-Path -LiteralPath $DirPath)) {
        return [IO.Path]::GetFullPath($DirPath).TrimEnd('\')
    }
    $item = Get-Item -LiteralPath $DirPath -Force
    if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -and $item.Target) {
        $rawTarget = ([string]@($item.Target)[0]) -replace '^\\\?\?\\', ''
        if ($rawTarget) {
            return [IO.Path]::GetFullPath($rawTarget).TrimEnd('\')
        }
    }
    return [IO.Path]::GetFullPath($item.FullName).TrimEnd('\')
}

function Get-RelativeWorkshopBridgeInfo([string]$TargetGameDir) {
    $gameFull = [IO.Path]::GetFullPath($TargetGameDir).TrimEnd('\')
    $oneUp    = Split-Path $gameFull -Parent
    if (-not $oneUp) { return $null }
    $twoUp    = Split-Path $oneUp -Parent
    if (-not $twoUp) { return $null }
    $wsContainer = Join-Path $twoUp 'workshop'
    $contentDir  = Join-Path $wsContainer 'content'
    $junc784150  = Join-Path $contentDir '784150'
    $markerFile  = Join-Path $wsContainer '.frontline-test-owned'
    return [pscustomobject]@{
        TwoUp       = $twoUp
        WsContainer = $wsContainer
        ContentDir  = $contentDir
        JunctionDir = $junc784150
        MarkerFile  = $markerFile
    }
}

function Ensure-RelativeWorkshopJunction([string]$TargetGameDir, [string]$RealWorkshop784150) {
    $info = Get-RelativeWorkshopBridgeInfo $TargetGameDir
    if (-not $info) { return }
    $realFull = [IO.Path]::GetFullPath($RealWorkshop784150).TrimEnd('\')
    $juncFull = [IO.Path]::GetFullPath($info.JunctionDir).TrimEnd('\')
    if ($juncFull.Equals($realFull, [StringComparison]::OrdinalIgnoreCase)) {
        return
    }
    if (Test-Path -LiteralPath $juncFull) {
        $item = Get-Item -LiteralPath $juncFull -Force
        if (-not ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Cannot create Workshop bridge junction because a real directory exists at: $juncFull"
        }
        $curTarget = (([string]@($item.Target)[0]) -replace '^\\\?\?\\', '').TrimEnd('\')
        if ([IO.Path]::GetFullPath($curTarget).TrimEnd('\').Equals($realFull, [StringComparison]::OrdinalIgnoreCase)) {
            return
        }
        throw "Existing Workshop junction at $juncFull points to unexpected target: $curTarget"
    }
    $wsExistedBefore = Test-Path -LiteralPath $info.WsContainer -PathType Container
    New-Item -ItemType Directory -Force -Path $info.ContentDir | Out-Null
    if (-not $wsExistedBefore -or (Test-Path -LiteralPath $info.MarkerFile -PathType Leaf)) {
        [IO.File]::WriteAllText($info.MarkerFile, 'Frontline 0.6.3 testbed workshop bridge', [Text.Encoding]::ASCII)
    }
    New-Item -ItemType Junction -Path $juncFull -Target $realFull | Out-Null
}

function Remove-RelativeWorkshopJunction([string]$TargetGameDir) {
    $info = Get-RelativeWorkshopBridgeInfo $TargetGameDir
    if (-not $info) { return }
    if (-not (Test-Path -LiteralPath $info.MarkerFile -PathType Leaf)) {
        return
    }
    if (Test-Path -LiteralPath $info.JunctionDir) {
        $jItem = Get-Item -LiteralPath $info.JunctionDir -Force
        if (-not ($jItem.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "SAFETY BLOCK: Expected NTFS junction at $($info.JunctionDir) but found non-reparse directory!"
        }
        # Single-argument [IO.Directory]::Delete ONLY unlinks the junction reparse point; NEVER touches target contents!
        [IO.Directory]::Delete([IO.Path]::GetFullPath($info.JunctionDir))
    }
    if ((Test-Path -LiteralPath $info.ContentDir -PathType Container) -and
        -not @(Get-ChildItem -LiteralPath $info.ContentDir -Force -ErrorAction SilentlyContinue).Count) {
        [IO.Directory]::Delete([IO.Path]::GetFullPath($info.ContentDir))
    }
    Remove-Item -LiteralPath $info.MarkerFile -Force -ErrorAction SilentlyContinue
    if ((Test-Path -LiteralPath $info.WsContainer -PathType Container) -and
        -not @(Get-ChildItem -LiteralPath $info.WsContainer -Force -ErrorAction SilentlyContinue).Count) {
        [IO.Directory]::Delete([IO.Path]::GetFullPath($info.WsContainer))
    }
}

function Get-ProtectedBinarySnapshot([string[]]$TargetGameDirs, [string]$SteamGameRoot, [string]$RealWorkshopRoot) {
    $snap = @{}
    $paths = New-Object Collections.Generic.List[string]
    foreach ($gd in $TargetGameDirs) {
        if (-not (Test-Path -LiteralPath $gd -PathType Container)) { continue }
        foreach ($rel in @('dinput8.dll', 'tesmioloader.dll', 'tesmioloader.ini', 'plugins\RepublicMP.dll')) {
            $paths.Add((Join-Path $gd $rel))
        }
    }
    if ($SteamGameRoot -and (Test-Path -LiteralPath $SteamGameRoot -PathType Container)) {
        $paths.Add((Join-Path $SteamGameRoot 'dinput8.dll'))
    }
    if ($RealWorkshopRoot -and (Test-Path -LiteralPath $RealWorkshopRoot -PathType Container)) {
        $paths.Add((Join-Path $RealWorkshopRoot '3835680832\plugins\frontline.dll'))
        $paths.Add((Join-Path $RealWorkshopRoot '3823543010\TesmioLoader\build\plugins\RepublicMP.dll'))
    }
    foreach ($p in $paths) {
        $full = [IO.Path]::GetFullPath($p)
        if ($snap.ContainsKey($full)) { continue }
        if (Test-Path -LiteralPath $full -PathType Leaf) {
            $snap[$full] = (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash
        } else {
            $snap[$full] = '<ABSENT>'
        }
    }
    return $snap
}

function Assert-ProtectedBinarySnapshot($BeforeSnap, [string]$ContextLabel) {
    foreach ($full in $BeforeSnap.Keys) {
        $expected = $BeforeSnap[$full]
        $actual = if (Test-Path -LiteralPath $full -PathType Leaf) {
            (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash
        } else {
            '<ABSENT>'
        }
        if ($actual -ne $expected) {
            throw "SAFETY VIOLATION ($ContextLabel): protected file changed: $full (before=$expected, after=$actual)"
        }
    }
}

function Remove-SafeOwnedSubtree([string]$TargetPath, [string]$AllowedParentRoot) {
    $fullTarget = [IO.Path]::GetFullPath($TargetPath)
    $fullRoot   = [IO.Path]::GetFullPath($AllowedParentRoot).TrimEnd('\') + '\'
    if (-not $fullTarget.StartsWith($fullRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to remove path outside allowed root ($fullRoot): $fullTarget"
    }
    if (-not (Test-Path -LiteralPath $fullTarget)) { return }
    $entry = Get-Item -LiteralPath $fullTarget -Force
    if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Refusing to delete NTFS junction/reparse point via subtree delete: $fullTarget"
    }
    Remove-Item -LiteralPath $fullTarget -Recurse -Force
}

function Assert-NoRunningSoviet64 {
    $procs = @(Get-Process -Name 'SOVIET64' -ErrorAction SilentlyContinue)
    if ($procs.Count -gt 0) {
        $pids = ($procs | ForEach-Object { $_.Id }) -join ','
        throw "SOVIET64.exe is currently running (PID=$pids). Close all game instances before staging or cleaning Frontline."
    }
}

function Get-FrontlineStatusForRoot([string]$RootDir, [bool]$IsSteamSharedOnly) {
    $rootFull = [IO.Path]::GetFullPath($RootDir)
    $resDir = Join-Path $rootFull 'media_soviet\resources'
    $resHits = @()
    if (Test-Path -LiteralPath $resDir -PathType Container) {
        foreach ($fname in $kResourceOwnedFiles) {
            if (Test-Path -LiteralPath (Join-Path $resDir $fname) -PathType Leaf) {
                $resHits += $fname
            }
        }
    }
    $vehHits = @()
    foreach ($kind in @('vehicles', 'airplanes', 'helicopters')) {
        $kDir = Join-Path $rootFull "media_soviet\$kind"
        if (Test-Path -LiteralPath $kDir -PathType Container) {
            foreach ($d in (Get-ChildItem -LiteralPath $kDir -Directory -Filter 'srwar_fl_*' -ErrorAction SilentlyContinue)) {
                $vehHits += "$kind/$($d.Name)"
            }
        }
    }
    $wip9101  = Test-Path -LiteralPath (Join-Path $rootFull 'media_soviet\workshop_wip\9100000001')
    $wip9102  = Test-Path -LiteralPath (Join-Path $rootFull 'media_soviet\workshop_wip\9100000002')
    $srwar    = Test-Path -LiteralPath (Join-Path $rootFull 'SRWar')
    $srwarLog = Test-Path -LiteralPath (Join-Path $rootFull 'SRWar.log') -PathType Leaf
    $flLoad   = Test-Path -LiteralPath (Join-Path $rootFull 'FrontlineLoader')

    $wsBridge = $false
    if (-not $IsSteamSharedOnly) {
        $bInfo = Get-RelativeWorkshopBridgeInfo $rootFull
        if ($bInfo -and (Test-Path -LiteralPath $bInfo.MarkerFile -PathType Leaf)) {
            $wsBridge = $true
        }
    }

    $pluginFiles = @()
    if (-not $IsSteamSharedOnly) {
        foreach ($pRel in @('FrontlineLoader\plugins', 'rml\plugins', 'plugins')) {
            $pDir = Join-Path $rootFull $pRel
            if (-not (Test-Path -LiteralPath $pDir -PathType Container)) { continue }
            foreach ($leaf in @('FrontlineResources.dll', 'FrontlineResources.ini', 'FrontlineResources.frontline-owned', 'frontline.dll', 'frontline.frontline-owned')) {
                if (Test-Path -LiteralPath (Join-Path $pDir $leaf) -PathType Leaf) {
                    $pluginFiles += "$pRel\$leaf"
                }
            }
            if (Test-Path -LiteralPath (Join-Path $pDir '.mp_session_ini')) {
                $pluginFiles += "$pRel\.mp_session_ini"
            }
        }
    }

    $artifactCount = $resHits.Count + $vehHits.Count + $pluginFiles.Count +
                     ([int]$wip9101) + ([int]$wip9102) + ([int]$srwar) +
                     ([int]$srwarLog) + ([int]$flLoad) + ([int]$wsBridge)

    $isInstalled = (-not $IsSteamSharedOnly) -and
                   ($resHits.Count -ge 8) -and
                   ($vehHits.Count -gt 0) -and
                   $wip9101 -and $wip9102 -and $srwar -and
                   ($pluginFiles -contains 'FrontlineLoader\plugins\FrontlineResources.dll' -or
                    $pluginFiles -contains 'rml\plugins\FrontlineResources.dll' -or
                    $pluginFiles -contains 'plugins\FrontlineResources.dll') -and
                   ($pluginFiles -contains 'FrontlineLoader\plugins\frontline.dll' -or
                    $pluginFiles -contains 'rml\plugins\frontline.dll' -or
                    $pluginFiles -contains 'plugins\frontline.dll')

    return [pscustomobject]@{
        Root          = $rootFull
        IsSteamRoot   = $IsSteamSharedOnly
        ResourceFiles = $resHits.Count
        FlVehicles    = $vehHits.Count
        Wip9100000001 = $wip9101
        Wip9100000002 = $wip9102
        SRWarDir      = $srwar
        SRWarLog      = $srwarLog
        FrontlineDir  = $flLoad
        WsBridge      = $wsBridge
        PluginEntries = $pluginFiles.Count
        TotalCount    = $artifactCount
        IsClean       = ($artifactCount -eq 0)
        IsInstalled   = $isInstalled
    }
}

function Clean-SharedMediaSoviet([string]$MediaRootParent) {
    if (-not $MediaRootParent -or -not (Test-Path -LiteralPath $MediaRootParent -PathType Container)) { return }

    $resDir = Join-Path $MediaRootParent 'media_soviet\resources'
    if (Test-Path -LiteralPath $resDir -PathType Container) {
        $physRes = Get-ResolvedPhysicalDirectory $resDir
        foreach ($fname in $kResourceOwnedFiles) {
            $fp = Join-Path $physRes $fname
            if (Test-Path -LiteralPath $fp -PathType Leaf) {
                Remove-Item -LiteralPath $fp -Force
            }
        }
    }

    foreach ($kind in @('vehicles', 'airplanes', 'helicopters')) {
        $kDir = Join-Path $MediaRootParent "media_soviet\$kind"
        if (-not (Test-Path -LiteralPath $kDir -PathType Container)) { continue }
        $physKindDir = Get-ResolvedPhysicalDirectory $kDir
        foreach ($entry in (Get-ChildItem -LiteralPath $physKindDir -Directory -Filter 'srwar_fl_*' -ErrorAction SilentlyContinue)) {
            if ($entry.Name -notmatch '^srwar_fl_[A-Za-z0-9_\-]+$') { continue }
            $markerPath = Join-Path $entry.FullName '.frontline-owned'
            $scriptPath = Join-Path $entry.FullName 'script.ini'
            $owned = (Test-Path -LiteralPath $markerPath -PathType Leaf)
            if (-not $owned -and (Test-Path -LiteralPath $scriptPath -PathType Leaf)) {
                $owned = ([IO.File]::ReadAllText($scriptPath) -match '\[FL\]')
            }
            if ($owned) {
                Remove-SafeOwnedSubtree -TargetPath $entry.FullName -AllowedParentRoot $physKindDir
            }
        }
    }
}

function Clean-GameInstance([string]$TargetGameDir) {
    if (-not (Test-Path -LiteralPath $TargetGameDir -PathType Container)) { return }
    $gameFull = [IO.Path]::GetFullPath($TargetGameDir)

    Remove-RelativeWorkshopJunction -TargetGameDir $gameFull
    Clean-SharedMediaSoviet -MediaRootParent $gameFull

    $wipRoot = Join-Path $gameFull 'media_soviet\workshop_wip'
    if (Test-Path -LiteralPath $wipRoot -PathType Container) {
        $physWip = Get-ResolvedPhysicalDirectory $wipRoot
        $def = Join-Path $physWip '9100000001'
        if (Test-Path -LiteralPath $def -PathType Container) {
            $defMarker = Join-Path $def '.frontline-owned'
            $defCfg    = Join-Path $def 'workshopconfig.ini'
            $isOwned   = (Test-Path -LiteralPath $defMarker -PathType Leaf) -or
                         ((Test-Path -LiteralPath $defCfg -PathType Leaf) -and ([IO.File]::ReadAllText($defCfg) -match '(?m)^\s*\$ITEM_ID\s+9100000001\s*$'))
            if ($isOwned) {
                Remove-SafeOwnedSubtree -TargetPath $def -AllowedParentRoot $physWip
            }
        }
        $fac = Join-Path $physWip '9100000002'
        if (Test-Path -LiteralPath $fac -PathType Container) {
            $facMarker = Join-Path $fac '.frontline-owned'
            $isOwned   = (Test-Path -LiteralPath $facMarker -PathType Leaf) -and
                         ([IO.File]::ReadAllText($facMarker).Trim() -match '^frontline-generated-(factories-v1|wpk-probe-v[1-4])$')
            if ($isOwned) {
                Remove-SafeOwnedSubtree -TargetPath $fac -AllowedParentRoot $physWip
            }
        }
    }

    foreach ($pRel in @('FrontlineLoader\plugins', 'rml\plugins', 'plugins')) {
        $pDir = Join-Path $gameFull $pRel
        if (-not (Test-Path -LiteralPath $pDir -PathType Container)) { continue }
        $sessIni = Join-Path $pDir '.mp_session_ini'
        if (Test-Path -LiteralPath $sessIni -PathType Container) {
            Remove-SafeOwnedSubtree -TargetPath $sessIni -AllowedParentRoot $pDir
        }
        $flMarker  = Join-Path $pDir 'frontline.frontline-owned'
        $resMarker = Join-Path $pDir 'FrontlineResources.frontline-owned'
        if (Test-Path -LiteralPath $flMarker -PathType Leaf) {
            foreach ($leaf in @('frontline.dll', 'frontline.frontline-owned')) {
                $lp = Join-Path $pDir $leaf
                if (Test-Path -LiteralPath $lp -PathType Leaf) { Remove-Item -LiteralPath $lp -Force }
            }
        }
        if (Test-Path -LiteralPath $resMarker -PathType Leaf) {
            foreach ($leaf in @('FrontlineResources.dll', 'FrontlineResources.ini', 'FrontlineResources.frontline-owned')) {
                $lp = Join-Path $pDir $leaf
                if (Test-Path -LiteralPath $lp -PathType Leaf) { Remove-Item -LiteralPath $lp -Force }
            }
        }
    }

    $flLoaderDir = Join-Path $gameFull 'FrontlineLoader'
    if (Test-Path -LiteralPath (Join-Path $flLoaderDir 'frontline.frontline-owned') -PathType Leaf) {
        Remove-SafeOwnedSubtree -TargetPath $flLoaderDir -AllowedParentRoot $gameFull
    }

    $rmlDir = Join-Path $gameFull 'rml'
    if (Test-Path -LiteralPath (Join-Path $rmlDir '.frontline-test-owned') -PathType Leaf) {
        Remove-SafeOwnedSubtree -TargetPath $rmlDir -AllowedParentRoot $gameFull
    }

    $srwarDir = Join-Path $gameFull 'SRWar'
    if (Test-Path -LiteralPath $srwarDir -PathType Container) {
        $srMarker = Join-Path $srwarDir '.frontline-owned'
        $srLang   = Join-Path $srwarDir 'install_language.txt'
        if ((Test-Path -LiteralPath $srMarker -PathType Leaf) -or (Test-Path -LiteralPath $srLang -PathType Leaf)) {
            Remove-SafeOwnedSubtree -TargetPath $srwarDir -AllowedParentRoot $gameFull
        }
    }

    $srwarLog = Join-Path $gameFull 'SRWar.log'
    if (Test-Path -LiteralPath $srwarLog -PathType Leaf) {
        Remove-Item -LiteralPath $srwarLog -Force
    }
}

function Install-FrontlineIntoGameInstance(
    [string]$TargetGameDir,
    [string]$ItemDir,
    [string]$WsRoot,
    [string]$Layout,
    [bool]$ApplyClientIniDiff,
    [Collections.Generic.HashSet[string]]$PopulatedPhysicalMediaDirs
) {
    $gameFull = [IO.Path]::GetFullPath($TargetGameDir)
    if (-not (Test-Path -LiteralPath (Join-Path $gameFull 'SOVIET64.exe') -PathType Leaf)) {
        throw "SOVIET64.exe not found in target GameDir: $gameFull"
    }

    Ensure-RelativeWorkshopJunction -TargetGameDir $gameFull -RealWorkshop784150 $WsRoot

    $pluginRel = switch ($Layout) {
        'Direct'  { 'FrontlineLoader\plugins' }
        'SML'     { 'rml\plugins' }
        'Plugins' { 'plugins' }
    }
    $pluginDir = Join-Path $gameFull $pluginRel
    New-Item -ItemType Directory -Force -Path $pluginDir | Out-Null

    if ($Layout -eq 'Direct') {
        [IO.File]::WriteAllText((Join-Path $gameFull 'FrontlineLoader\frontline.frontline-owned'), 'Frontline 0.6.3 test-staged')
    } elseif ($Layout -eq 'SML') {
        [IO.File]::WriteAllText((Join-Path $gameFull 'rml\.frontline-test-owned'), 'Frontline 0.6.3 test-staged')
    }

    # 1. Stage SRWar data, sounds, music, and install_language.txt
    $srwarDst = Join-Path $gameFull 'SRWar'
    New-Item -ItemType Directory -Force -Path $srwarDst | Out-Null
    [IO.File]::WriteAllText((Join-Path $srwarDst '.frontline-owned'), 'Frontline 0.6.3 test-staged')
    Copy-Item -Path (Join-Path $ItemDir 'data\*') -Destination $srwarDst -Recurse -Force
    foreach ($sub in @('sounds', 'music')) {
        $subSrc = Join-Path $ItemDir $sub
        if (Test-Path -LiteralPath $subSrc -PathType Container) {
            Copy-Item -LiteralPath $subSrc -Destination $srwarDst -Recurse -Force
        }
    }
    $utf8NoBom = New-Object Text.UTF8Encoding($false)
    [IO.File]::WriteAllText((Join-Path $srwarDst 'install_language.txt'), "language=en`r`nname=English`r`n", $utf8NoBom)

    # 2. Stage FrontlineResources.dll + FrontlineResources.ini + frontline.dll (NEVER touching dinput8.dll or tesmioloader.dll!)
    $srcResDll  = Join-Path $ItemDir 'plugins\FrontlineResources.dll'
    $srcResIni  = Join-Path $ItemDir 'plugins\FrontlineResources.ini'
    $srcMainDll = Join-Path $ItemDir 'plugins\frontline.dll'

    Copy-Item -LiteralPath $srcResDll -Destination (Join-Path $pluginDir 'FrontlineResources.dll') -Force
    $iniText = [IO.File]::ReadAllText($srcResIni)
    if ($ApplyClientIniDiff) {
        $patched = [regex]::Replace($iniText, '(?m)^(\s*price_report\s*=\s*)1(\s*)$', '${1}0${2}')
        if ($patched -eq $iniText) {
            throw "Failed to apply Client INI test mutation (price_report = 0) to $srcResIni"
        }
        $iniText = $patched
    }
    [IO.File]::WriteAllText((Join-Path $pluginDir 'FrontlineResources.ini'), $iniText, $utf8NoBom)
    [IO.File]::WriteAllText((Join-Path $pluginDir 'FrontlineResources.frontline-owned'), 'Frontline 0.6.3')

    Copy-Item -LiteralPath $srcMainDll -Destination (Join-Path $pluginDir 'frontline.dll') -Force
    [IO.File]::WriteAllText((Join-Path $pluginDir 'frontline.frontline-owned'), 'Frontline 0.6.3')

    # 3. Stage shared resource icons & steel_composite cargo mesh into media_soviet\resources (once per physical junction target)
    $resDir = Join-Path $gameFull 'media_soviet\resources'
    $physResDir = Get-ResolvedPhysicalDirectory $resDir
    if ($PopulatedPhysicalMediaDirs.Add("RES|$physResDir")) {
        $stockSteelNmf = Join-Path $physResDir 'steel.nmf'
        $stockSteelMtl = Join-Path $physResDir 'steel.mtl'
        if (-not (Test-Path -LiteralPath $stockSteelNmf -PathType Leaf) -or -not (Test-Path -LiteralPath $stockSteelMtl -PathType Leaf)) {
            throw "Stock steel.nmf / steel.mtl missing in: $physResDir"
        }
        $latin1  = [Text.Encoding]::GetEncoding(28591)
        $mtlText = $latin1.GetString([IO.File]::ReadAllBytes($stockSteelMtl))
        $oldTex  = '$TEXTURE 0 resources/steel.dds'
        if (-not $mtlText.Contains($oldTex)) {
            throw "Stock steel.mtl missing '$oldTex' in: $stockSteelMtl"
        }
        $mtlBytes = $latin1.GetBytes($mtlText.Replace($oldTex, '$TEXTURE 0 resources/frontline_steel_composite.dds'))

        Copy-Item -LiteralPath (Join-Path $ItemDir 'data\frontline_equipment.png')       -Destination (Join-Path $physResDir 'frontline_equipment.png') -Force
        Copy-Item -LiteralPath (Join-Path $ItemDir 'data\frontline_ammo_light.png')      -Destination (Join-Path $physResDir 'frontline_ammo_light.png') -Force
        Copy-Item -LiteralPath (Join-Path $ItemDir 'data\frontline_ammo_heavy.png')      -Destination (Join-Path $physResDir 'frontline_ammo_heavy.png') -Force
        Copy-Item -LiteralPath (Join-Path $ItemDir 'data\frontline_steel_composite.png') -Destination (Join-Path $physResDir 'frontline_steel_composite.png') -Force
        Copy-Item -LiteralPath (Join-Path $ItemDir 'data\frontline_steel_composite.dds') -Destination (Join-Path $physResDir 'frontline_steel_composite.dds') -Force
        Copy-Item -LiteralPath $stockSteelNmf                                            -Destination (Join-Path $physResDir 'frontline_steel_composite.nmf') -Force
        [IO.File]::WriteAllBytes((Join-Path $physResDir 'frontline_steel_composite.mtl'), $mtlBytes)
        [IO.File]::WriteAllText((Join-Path $physResDir $kResourceOwnedMarker), 'Frontline 0.6.3 resource icons', [Text.Encoding]::ASCII)
    }

    # 4. Generate [FL] vehicles in media_soviet\{vehicles,airplanes,helicopters} (once per physical junction target)
    $physVehDir = Get-ResolvedPhysicalDirectory (Join-Path $gameFull 'media_soviet\vehicles')
    if ($PopulatedPhysicalMediaDirs.Add("VEH|$physVehDir")) {
        & (Join-Path $ItemDir 'tools\fl.ps1') -GameDir $gameFull -WorkshopDir $WsRoot | Out-Host
        foreach ($kind in @('vehicles', 'airplanes', 'helicopters')) {
            $pKind = Get-ResolvedPhysicalDirectory (Join-Path $gameFull "media_soviet\$kind")
            foreach ($flDir in (Get-ChildItem -LiteralPath $pKind -Directory -Filter 'srwar_fl_*' -ErrorAction SilentlyContinue)) {
                [IO.File]::WriteAllText((Join-Path $flDir.FullName '.frontline-owned'), 'frontline-generated-vehicle-v1', [Text.Encoding]::ASCII)
            }
        }
    }

    # 5. Generate per-instance workshop_wip\9100000001 (Defence) and 9100000002 (Military Factories)
    & (Join-Path $ItemDir 'tools\defence.ps1')   -GameDir $gameFull -WorkshopDir $WsRoot | Out-Host
    & (Join-Path $ItemDir 'tools\factories.ps1') -GameDir $gameFull -WorkshopDir $WsRoot | Out-Host
}

$steamGameRoot = Resolve-SteamGameRoot
$wsRootForSnap = $null
try { $wsRootForSnap = Resolve-WorkshopRoot -ExplicitWorkshopDir $WorkshopDir } catch { $wsRootForSnap = $null }

$targetDirs = if ($GameDir -and $GameDir.Count -gt 0) {
    @($GameDir | ForEach-Object { [IO.Path]::GetFullPath($_) })
} else {
    @([IO.Path]::GetFullPath($defaultHostDir), [IO.Path]::GetFullPath($defaultClientDir))
}

if ($Action -eq 'Install') {
    Assert-NoRunningSoviet64
    foreach ($td in $targetDirs) {
        if ($steamGameRoot -and $td.TrimEnd('\').Equals($steamGameRoot.TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)) {
            throw "SAFETY BLOCK: Refusing to run -Action Install directly on live Steam game root ($steamGameRoot). Target isolated testbeds only."
        }
    }
    $wsRoot = Resolve-WorkshopRoot -ExplicitWorkshopDir $WorkshopDir
    $flItem = Resolve-FrontlinePackageDir -ExplicitItemDir $FrontlineItemDir -ResolvedWorkshopRoot $wsRoot

    $beforeSnap = Get-ProtectedBinarySnapshot -TargetGameDirs $targetDirs -SteamGameRoot $steamGameRoot -RealWorkshopRoot $wsRoot
    $populatedMedia = New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)

    foreach ($td in $targetDirs) {
        $isClientDir = ($td -match 'test-client') -or (($targetDirs.Count -eq 1) -and $MutateClientIni)
        $applyDiff   = [bool]($MutateClientIni -and $isClientDir)
        Write-Host "[STAGE-FL] Installing Frontline 0.6.3 ($PluginLayout, clientIniDiff=$applyDiff) -> $td" -ForegroundColor Cyan
        Install-FrontlineIntoGameInstance `
            -TargetGameDir $td `
            -ItemDir $flItem `
            -WsRoot $wsRoot `
            -Layout $PluginLayout `
            -ApplyClientIniDiff $applyDiff `
            -PopulatedPhysicalMediaDirs $populatedMedia
    }
    Assert-ProtectedBinarySnapshot -BeforeSnap $beforeSnap -ContextLabel 'Post-Install'
}
elseif ($Action -eq 'Clean') {
    Assert-NoRunningSoviet64
    $beforeSnap = Get-ProtectedBinarySnapshot -TargetGameDirs $targetDirs -SteamGameRoot $steamGameRoot -RealWorkshopRoot $wsRootForSnap
    foreach ($td in $targetDirs) {
        Write-Host "[STAGE-FL] Cleaning Frontline artifacts -> $td" -ForegroundColor Cyan
        Clean-GameInstance -TargetGameDir $td
    }
    if ($steamGameRoot) {
        Write-Host "[STAGE-FL] Cleaning shared Steam media_soviet Frontline artifacts -> $steamGameRoot" -ForegroundColor Cyan
        Clean-SharedMediaSoviet -MediaRootParent $steamGameRoot
    }
    Assert-ProtectedBinarySnapshot -BeforeSnap $beforeSnap -ContextLabel 'Post-Clean'
}

# Report Status across all target dirs + live Steam shared media_soviet
$statusRows = New-Object Collections.Generic.List[object]
foreach ($td in $targetDirs) {
    if (Test-Path -LiteralPath $td -PathType Container) {
        $statusRows.Add((Get-FrontlineStatusForRoot -RootDir $td -IsSteamSharedOnly $false))
    }
}
if ($steamGameRoot -and (Test-Path -LiteralPath $steamGameRoot -PathType Container)) {
    $alreadyListed = $false
    foreach ($td in $targetDirs) {
        if ($td.TrimEnd('\').Equals($steamGameRoot.TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)) {
            $alreadyListed = $true
        }
    }
    if (-not $alreadyListed) {
        $statusRows.Add((Get-FrontlineStatusForRoot -RootDir $steamGameRoot -IsSteamSharedOnly $true))
    }
}

foreach ($row in $statusRows) {
    $tag = if ($row.IsClean) { 'CLEAN' } elseif ($row.IsInstalled) { 'INSTALLED' } else { 'PARTIAL' }
    Write-Host ("[STAGE-FL] STATUS [{0}] root={1} | res={2} veh={3} wip9101={4} wip9102={5} SRWar={6} srLog={7} flLoader={8} wsBridge={9} plugins={10} total={11}" -f `
        $tag, $row.Root, $row.ResourceFiles, $row.FlVehicles, ([int]$row.Wip9100000001), ([int]$row.Wip9100000002), `
        ([int]$row.SRWarDir), ([int]$row.SRWarLog), ([int]$row.FrontlineDir), ([int]$row.WsBridge), $row.PluginEntries, $row.TotalCount)
}

if ($RequireClean) {
    $dirty = @($statusRows | Where-Object { -not $_.IsClean })
    if ($dirty.Count -gt 0) {
        Write-Error ("Frontline status is NOT clean on: " + (($dirty | ForEach-Object { $_.Root }) -join '; '))
        exit 1
    }
}
if ($RequireInstalled) {
    $missing = @($statusRows | Where-Object { (-not $_.IsSteamRoot) -and (-not $_.IsInstalled) })
    if ($missing.Count -gt 0) {
        Write-Error ("Frontline is NOT fully installed on: " + (($missing | ForEach-Object { $_.Root }) -join '; '))
        exit 1
    }
}
exit 0
