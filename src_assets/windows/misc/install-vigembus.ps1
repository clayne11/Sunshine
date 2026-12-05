param(
    [Parameter(Mandatory = $true)]
    [string]$InstallDir
)

$ErrorActionPreference = 'Stop'
$configDir = Join-Path $InstallDir 'config'
$configFile = Join-Path $configDir 'sunshine.conf'
$settings = if (Test-Path -LiteralPath $configFile) { [IO.File]::ReadAllText($configFile) } else { '' }
if ($settings -match '(?mi)^\s*gamepad_driver\s*=' -or
    ($settings -match '(?mi)^\s*gamepad\s*=\s*([^\s#]+)' -and $Matches[1] -notin 'auto', 'x360', 'ds4')) {
    return $false
}

$driver = Get-CimInstance Win32_SystemDriver -Filter "Name='ViGEmBus' AND State='Running'"
$restart = $false
if (!$driver) {
    $installer = Join-Path $InstallDir 'drivers\vigembus\ViGEmBus_1.22.0_x64_x86_arm64.exe'
    if ((Get-FileHash -LiteralPath $installer -Algorithm SHA256).Hash -ne '89220A7865076B342892F98865F3499FB7C4CFD673159E89D352C360FD014C6A') {
        throw 'The bundled ViGEmBus installer did not match its expected hash.'
    }
    $signature = Get-AuthenticodeSignature -LiteralPath $installer
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notlike 'CN=Nefarius Software Solutions e.U.,*') {
        throw 'Windows could not verify the ViGEmBus installer signature.'
    }
    $setup = Start-Process -FilePath $installer -ArgumentList '/quiet', '/norestart' -Wait -PassThru -WindowStyle Hidden
    if ($setup.ExitCode -notin 0, 3010, 1641) {
        throw "ViGEmBus setup exited with code $($setup.ExitCode)."
    }
    $restart = $setup.ExitCode -in 3010, 1641
    if (!$restart -and !(Get-CimInstance Win32_SystemDriver -Filter "Name='ViGEmBus' AND State='Running'")) {
        throw 'Windows did not report ViGEmBus running after setup.'
    }
}

New-Item -Path $configDir -ItemType Directory -Force | Out-Null
[IO.File]::AppendAllText($configFile, "`r`ngamepad_driver = vigembus`r`n")
if ($settings -notmatch '(?mi)^\s*gamepad\s*=') {
    [IO.File]::AppendAllText($configFile, "gamepad = x360`r`n")
}
return $restart
