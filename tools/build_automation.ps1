param(
    [Parameter(Mandatory=$true)][string]$Python,
    [Parameter(Mandatory=$true)][string]$BuildDirectory
)
$ErrorActionPreference = 'Stop'
$sourceRoot = Split-Path $PSScriptRoot -Parent
$automationBuild = [IO.Path]::GetFullPath($BuildDirectory)
New-Item -ItemType Directory -Force -Path $automationBuild | Out-Null
$venv = Join-Path $automationBuild 'venv'
$venvPython = Join-Path $venv 'Scripts/python.exe'
if (!(Test-Path -LiteralPath $venvPython)) {
    & $Python -m venv $venv
    if ($LASTEXITCODE -ne 0) { throw 'Could not create automation build environment.' }
}
& $venvPython -m pip install --disable-pip-version-check -r (Join-Path $PSScriptRoot 'automation_requirements.txt')
if ($LASTEXITCODE -ne 0) { throw 'Could not install automation build dependencies.' }
$arguments = @(
    '-m', 'PyInstaller', '--noconfirm', '--clean', '--onedir', '--console',
    '--name', 'CabbirdAutomation', '--distpath', (Join-Path $automationBuild 'dist'),
    '--workpath', (Join-Path $automationBuild 'work'), '--specpath', $automationBuild,
    '--paths', $PSScriptRoot,
    '--add-data', "$(Join-Path $PSScriptRoot 'release_bot/templates');release_bot/templates",
    '--add-data', "$(Join-Path $PSScriptRoot 'craft_bot/templates');craft_bot/templates",
    (Join-Path $PSScriptRoot 'cabbird_automation.py')
)
& $venvPython @arguments
if ($LASTEXITCODE -ne 0) { throw 'Could not bundle automation helpers.' }
$licenseRoot = Join-Path $automationBuild 'dist/CabbirdAutomation/licenses'
New-Item -ItemType Directory -Force -Path $licenseRoot | Out-Null
$site = Join-Path $venv 'Lib/site-packages'
Get-ChildItem -LiteralPath $site -Directory -Filter '*.dist-info' | ForEach-Object {
    $package = $_
    $files = Get-ChildItem -LiteralPath $package.FullName -Recurse -File | Where-Object { $_.Name -match '^(LICENSE|COPYING|NOTICE)' }
    foreach ($file in $files) {
        $relative = $file.FullName.Substring($package.FullName.Length + 1)
        $destination = Join-Path $licenseRoot (Join-Path $package.Name $relative)
        New-Item -ItemType Directory -Force -Path (Split-Path $destination -Parent) | Out-Null
        Copy-Item -LiteralPath $file.FullName -Destination $destination -Force
    }
}
Set-Content -LiteralPath (Join-Path $automationBuild 'ready.stamp') -Value 'Cabbird automation helpers built.'
