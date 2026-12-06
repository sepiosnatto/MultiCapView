# MultiCapView の Release ビルド。
#
# GitHub Actions（.github/workflows/release.yml）から呼ばれます。手元の Windows でも実行できます。
#   pwsh -File scripts/build-release.ps1              … ビルドして dist\ にまとめる
#   pwsh -File scripts/build-release.ps1 -Tag v0.1.0  … ビルドして GitHub Release も作成
#
# 環境変数: INPUT_TAG（workflow_dispatch の入力）, GITHUB_REF, GITHUB_SHA, GH_TOKEN（Release 作成に使う）
param(
    [string]$Tag = $env:INPUT_TAG
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Write-Step([string]$text) {
    Write-Host ""
    Write-Host "=== $text ==="
}

# 0. アプリのバージョンを決める
#    タグからビルドするときは、タグ名（v0.2.0 → 0.2.0）をアプリのバージョンにして
#    CMake へ -DMCV_APP_VERSION=... で渡す（「ヘルプ」メニューの表示とアップデート確認に使う）。
$versionFromTag = $null
$tagForVersion = $Tag
if ([string]::IsNullOrWhiteSpace($tagForVersion) -and $env:GITHUB_REF -like 'refs/tags/*') {
    $tagForVersion = $env:GITHUB_REF.Substring('refs/tags/'.Length)
}
if (-not [string]::IsNullOrWhiteSpace($tagForVersion)) {
    if ($tagForVersion -notmatch '^[vV]?([0-9]+\.[0-9]+\.[0-9]+(?:[-+][0-9A-Za-z.\-]+)?)$') {
        throw "タグ名からバージョンを読み取れません: $tagForVersion（例: v0.2.0）"
    }
    $versionFromTag = $Matches[1]
}

# 1. Visual Studio の C++ ビルド環境に入る（VS 2022 / 2026 のどちらでもよい）
Write-Step 'Visual Studio のビルド環境を準備'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe が見つかりません: $vswhere"
}
$vsPath = & $vswhere -latest -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -property installationPath
if (-not $vsPath) {
    throw 'C++ のビルドツールが入っている Visual Studio が見つかりません（「C++ によるデスクトップ開発」ワークロードが必要です）'
}
Write-Host "Visual Studio: $vsPath"

$devShell = Join-Path $vsPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
if (-not (Test-Path $devShell)) {
    throw "DevShell が見つかりません: $devShell"
}
Import-Module $devShell
Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null

# 2. 構成とビルド（Ninja + MSVC。Visual Studio のジェネレーター名に依存しない）
Write-Step 'CMake の構成（Ninja / Release / x64 / ランタイム静的リンク）'
$cmakeArgs = @(
    '-S', '.',
    '-B', 'build',
    '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release',
    '-DMCV_STATIC_RUNTIME=ON'
)
if ($versionFromTag) {
    Write-Host "アプリのバージョン（タグから）: $versionFromTag"
    $cmakeArgs += "-DMCV_APP_VERSION=$versionFromTag"
}
cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) {
    throw "CMake の構成に失敗しました (exit $LASTEXITCODE)"
}

Write-Step 'ビルド'
cmake --build build --parallel
if ($LASTEXITCODE -ne 0) {
    throw "ビルドに失敗しました (exit $LASTEXITCODE)"
}

# 3. バージョンを決める（ログと、成果物の確認用）
if ($versionFromTag) {
    $version = $versionFromTag
} else {
    $match = Select-String -Path CMakeLists.txt `
        -Pattern 'project\s*\(\s*MultiCapView\s+VERSION\s+([0-9]+(?:\.[0-9]+)*)' | Select-Object -First 1
    if (-not $match) {
        throw 'CMakeLists.txt からバージョンを読み取れませんでした'
    }
    $version = $match.Matches[0].Groups[1].Value
}
Write-Host "MultiCapView $version"

# 4. 成果物（exe と SHA-256）を dist にまとめる
Write-Step '成果物をまとめる'
if (Test-Path dist) {
    Remove-Item -Recurse -Force dist
}
New-Item -ItemType Directory -Force -Path dist | Out-Null

$exe = Get-ChildItem -Path build -Recurse -Filter MultiCapView.exe |
    Where-Object { $_.FullName -notmatch 'CMakeFiles' } |
    Select-Object -First 1
if (-not $exe) {
    throw 'build の中に MultiCapView.exe が見つかりませんでした'
}
Copy-Item $exe.FullName -Destination (Join-Path $PWD 'dist\MultiCapView.exe') -Force
$hash = (Get-FileHash 'dist\MultiCapView.exe' -Algorithm SHA256).Hash.ToLower()
"$hash  MultiCapView.exe" | Set-Content -Encoding ascii 'dist\MultiCapView.exe.sha256'
Get-ChildItem dist | Format-Table Name, Length

# 5. Release の作成 / 更新（タグの指定があるときだけ）
if ([string]::IsNullOrWhiteSpace($Tag) -and $env:GITHUB_REF -like 'refs/tags/*') {
    $Tag = $env:GITHUB_REF.Substring('refs/tags/'.Length)
}
if ([string]::IsNullOrWhiteSpace($Tag)) {
    Write-Host ''
    Write-Host 'タグの指定がないので Release は作成しません（ビルドと成果物の保存だけ）。'
    exit 0
}

Write-Step "GitHub Release: $Tag"
gh release view $Tag *> $null
if ($LASTEXITCODE -eq 0) {
    Write-Host "既存の Release $Tag にアセットを差し替えます"
    gh release upload $Tag 'dist\MultiCapView.exe' 'dist\MultiCapView.exe.sha256' --clobber
} else {
    $ghArgs = @(
        $Tag,
        'dist\MultiCapView.exe',
        'dist\MultiCapView.exe.sha256',
        '--title', "MultiCapView $Tag",
        '--generate-notes'
    )
    # タグの push ではなく手動実行のときは、その時点のコミットにタグを作る
    if ($env:GITHUB_REF -notlike 'refs/tags/*') {
        $ghArgs += @('--target', $env:GITHUB_SHA)
    }
    gh release create @ghArgs
}
if ($LASTEXITCODE -ne 0) {
    throw "Release の作成 / 更新に失敗しました (exit $LASTEXITCODE)"
}
Write-Host "Release: https://github.com/sepiosnatto/MultiCapView/releases/tag/$Tag"
