# 初回は build\build_init.cmd でビルドツールと外部ライブラリを準備する。
# Spectre 対応ライブラリを使う正式ビルドの例
# .\build\build_fast.ps1 -Mode Release -NoSpectre:$false
[CmdletBinding()]
param(
    [ValidateSet('Fast', 'Release')]
    [string]$Mode = 'Fast',
    [ValidateSet('x64', 'Win32', 'ARM64')]
    [string]$Platform = 'x64',
    [switch]$SkipPlugins,
    [switch]$SkipSdk,
    [switch]$Rebuild,
    [switch]$NoSpectre = $true
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$hostArch = $env:PROCESSOR_ARCHITECTURE
if ($env:PROCESSOR_ARCHITEW6432) { $hostArch = $env:PROCESSOR_ARCHITEW6432 }
$flavor = @{ x64 = 'Release64'; Win32 = 'Release32'; ARM64 = 'ReleaseARM64' }[$Platform]
$bin = Join-Path $root "bin\$flavor"
$sdkInclude = Join-Path $root "sdk\include\$flavor"
$sdkLib = Join-Path $root "sdk\lib\$flavor"
$sdkStamp = Join-Path $root "SystemInformer\obj\$flavor\build_fast.sdk"
$times = [ordered]@{}

function Find-MSBuild {
    $folders = @([Environment]::GetEnvironmentVariable('ProgramFiles(x86)'), $env:ProgramFiles, $env:ProgramW6432) |
        Where-Object { $_ } | Select-Object -Unique
    $vswhere = Get-Command vswhere.exe -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty Source
    foreach ($folder in $folders) {
        if ($vswhere) { break }
        $candidate = Join-Path $folder 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { $vswhere = $candidate }
    }

    $installations = @()
    if ($vswhere) {
        $installation = & $vswhere -latest -prerelease -products '*' -requires Microsoft.Component.MSBuild -property installationPath
        if ($LASTEXITCODE -eq 0 -and $installation) { $installations += $installation }
    }
    foreach ($version in '18', '2026', '2022') {
        foreach ($folder in $folders) {
            foreach ($edition in 'Community', 'Professional', 'Enterprise', 'BuildTools') {
                $installations += "$folder\Microsoft Visual Studio\$version\$edition"
            }
        }
    }
    # 並列ビルドではホストと同じアーキテクチャの MSBuild を優先する。
    foreach ($installation in $installations) {
        $dir = Join-Path $installation 'MSBuild\Current\Bin'
        foreach ($path in "$dir\$hostArch\MSBuild.exe", "$dir\MSBuild.exe") {
            if (Test-Path -LiteralPath $path -PathType Leaf) { return $path }
        }
    }
    throw 'MSBuild.exe が見つかりません。Visual Studio の C++ ビルドツールを確認してください。'
}

function Find-CustomBuildTool {
    # ホストと同じアーキテクチャの CustomBuildTool.exe を最優先で選ぶ。
    $architectures = switch ($hostArch) {
        'ARM64' { @('arm64', 'amd64', 'x86') }
        'AMD64' { @('amd64', 'x86') }
        default { @('x86') }
    }
    foreach ($name in $architectures) {
        $candidate = Get-Item -LiteralPath "tools\CustomBuildTool\bin\Release\$name\CustomBuildTool.exe" -ErrorAction SilentlyContinue
        if ($candidate) { return $candidate }
    }
    throw 'CustomBuildTool.exe が見つかりません。build\build_init.cmd を実行してください。'
}

function Test-SdkCurrent {
    param([System.IO.FileInfo]$Tool)

    foreach ($name in 'SystemInformer.lib', 'SystemInformer.pdb') {
        $source = Get-Item -LiteralPath (Join-Path $bin $name) -ErrorAction SilentlyContinue
        $output = Get-Item -LiteralPath (Join-Path $sdkLib $name) -ErrorAction SilentlyContinue
        if (-not $source -or -not $output -or $output.LastWriteTimeUtc -lt $source.LastWriteTimeUtc -or $output.Length -ne $source.Length) {
            return $false
        }
    }

    # 内容が変わらない公開ヘッダーは生成時刻が進まないため、前回成功時の記録と比較する。
    $headers = @('phdk.h', 'phapppub.h', 'phappres.h', 'phappresource.h', 'ph.h', 'kphapi.h')
    if (Test-Path -LiteralPath $sdkStamp -PathType Leaf) {
        $headers += Get-Content -LiteralPath $sdkStamp -Encoding UTF8
        $since = [IO.File]::GetLastWriteTimeUtc($sdkStamp)
    } else {
        $since = [IO.File]::GetLastWriteTimeUtc((Join-Path $sdkLib 'SystemInformer.lib'))
    }
    if ($Tool.LastWriteTimeUtc -gt $since) { return $false }
    $outputs = @{}
    foreach ($header in Get-ChildItem -LiteralPath $sdkInclude -File -Filter '*.h' -ErrorAction SilentlyContinue) {
        $outputs[$header.Name] = $header.LastWriteTimeUtc
    }
    foreach ($name in $headers) {
        if (-not $outputs.ContainsKey($name)) { return $false }
    }

    $inputs = Get-Item -LiteralPath "$bin\SystemInformer.exe", 'SystemInformer\resource.h', 'SystemInformer\sdk\readme.txt'
    $inputs += Get-ChildItem -LiteralPath 'SystemInformer\include', 'SystemInformer\sdk', 'phlib\include', 'kphlib\include' -Filter '*.h' -File
    $inputs += Get-ChildItem -LiteralPath 'SystemInformer\resources' -File
    foreach ($file in $inputs) {
        if ($file.LastWriteTimeUtc -gt $since) { return $false }
        $name = if ($file.Name -eq 'resource.h') { 'phappresource.h' } else { $file.Name }
        if ($outputs.ContainsKey($name) -and $outputs[$name] -lt $file.LastWriteTimeUtc) { return $false }
    }
    return $true
}

function Copy-Languages {
    $generated = Join-Path $root 'localization\generated'
    if (-not (Test-Path -LiteralPath $generated -PathType Container)) { return }
    $dest = Join-Path $bin 'Resources\Languages'
    $copied = 0
    foreach ($file in Get-ChildItem -LiteralPath $generated -Filter '*.phl' -File -Recurse) {
        $path = Join-Path $dest $file.Name
        $existing = Get-Item -LiteralPath $path -ErrorAction SilentlyContinue
        if ($existing -and $existing.Length -eq $file.Length) {
            if ($existing.LastWriteTimeUtc -eq $file.LastWriteTimeUtc) { continue }
            if ((Get-FileHash -LiteralPath $path).Hash -eq (Get-FileHash -LiteralPath $file.FullName).Hash) { continue }
        }
        if ($copied -eq 0) { [void][IO.Directory]::CreateDirectory($dest) }
        Copy-Item -LiteralPath $file.FullName -Destination $path -Force
        $copied++
    }
    Write-Host "言語ファイルの更新件数 $copied"
}

function Invoke-Phase {
    param([string]$Name, [scriptblock]$Action)
    Write-Host "[$Name]"
    $watch = [Diagnostics.Stopwatch]::StartNew()
    try {
        & $Action
    } finally {
        $times[$Name] = $watch.Elapsed.TotalSeconds
    }
}

function Invoke-Tool {
    param([string]$Path, [string[]]$Arguments)
    & $Path @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Path が終了コード $LASTEXITCODE で失敗しました。" }
}

$total = [Diagnostics.Stopwatch]::StartNew()
$previousNoPause = $env:SI_NO_PAUSE
Push-Location -LiteralPath $root
try {
    $env:SI_NO_PAUSE = '1'
    Write-Host "ビルドモード $Mode  構成 Release|$Platform"
    $msbuild = Invoke-Phase 'MSBuild の検出' { Find-MSBuild }
    $options = @(
        '/m', '/nologo', '/v:minimal', '/p:Configuration=Release', "/p:Platform=$Platform",
        '/p:UseMultiToolTask=true', '/p:EnforceProcessCountAcrossBuilds=true',
        '/p:SiScriptBuild=true'
    )
    if ($Mode -eq 'Fast') {
        # kphlib は共通設定の読み込み後にプロパティを再指定するため、コマンドラインでも固定する。
        $options += '/p:SiFastBuild=true', '/p:WholeProgramOptimization=false', '/p:LinkIncremental=true'
    } else {
        $options += '/p:SiFastBuild=false'
    }
    if ($NoSpectre) { $options += '/p:SpectreMitigation=false' }

    Invoke-Phase '本体と peview' {
        $target = if ($Rebuild) { '/t:SystemInformer:Rebuild;peview:Rebuild' } else { '/t:SystemInformer;peview' }
        Invoke-Tool $msbuild (@('SystemInformer.sln', $target) + $options)
    }

    if (-not $SkipPlugins) {
        if (-not $SkipSdk) {
            Invoke-Phase 'SDK' {
                $tool = Find-CustomBuildTool
                if ($Mode -eq 'Release' -or -not (Test-SdkCurrent $tool)) {
                    Invoke-Tool $tool.FullName @('-sdk', '-Release', "-$Platform")
                    Get-ChildItem -LiteralPath $sdkInclude -Filter '*.h' -File |
                        Select-Object -ExpandProperty Name | Set-Content -LiteralPath $sdkStamp -Encoding UTF8
                } else {
                    Write-Host 'SDK は最新です。生成を省略します。'
                }
            }
        }
        Invoke-Phase 'プラグイン' {
            $target = if ($Rebuild) { '/t:Rebuild' } else { '/t:Build' }
            Invoke-Tool $msbuild (@('plugins\Plugins.sln', $target) + $options)
        }
    }
    Invoke-Phase '言語ファイル' { Copy-Languages }
} finally {
    $env:SI_NO_PAUSE = $previousNoPause
    Pop-Location
    $total.Stop()
    Write-Host ''
    Write-Host 'ビルド所要時間'
    foreach ($phase in $times.GetEnumerator()) {
        Write-Host ('  {0}  {1:N2} 秒' -f $phase.Key, $phase.Value)
    }
    Write-Host ('  合計  {0:N2} 秒' -f $total.Elapsed.TotalSeconds)
}
