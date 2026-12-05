param(
    [Parameter(Mandatory = $true)]
    [string]$InstallDir
)

$ErrorActionPreference = 'Stop'
$configFile = Join-Path $InstallDir 'config\sunshine.conf'
if ([IO.File]::ReadAllText($configFile) -match '(?m)^\s*microphone_sink\s*=') {
    return $false
}

$installed = Get-PnpDevice -PresentOnly -Class Media -ErrorAction SilentlyContinue | Where-Object {
    $ids = Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue
    $_.Status -eq 'OK' -and $ids.Data -contains 'VBAudioVACWDM'
}
if (!$installed) {
    $archive = Join-Path $InstallDir 'drivers\vb-cable\VBCABLE_Driver_Pack46.zip'
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne 'BC44E8974191A5A2427D6C979E2DAB08DBB09925F3F435DFA2F0BA3E45B6EB90') {
        throw 'The bundled VB-CABLE archive did not match its expected hash.'
    }

    $audioInfo = Join-Path $InstallDir 'tools\audio-info.exe'
    $defaults = & $audioInfo --get-defaults
    if ($LASTEXITCODE -ne 0) {
        throw 'Could not read the current Windows audio defaults.'
    }
    $driverDir = Join-Path (Split-Path $archive) 'pack46'
    Expand-Archive -LiteralPath $archive -DestinationPath $driverDir -Force
    $setup = Join-Path $driverDir 'VBCABLE_Setup_x64.exe'
    $signature = Get-AuthenticodeSignature -LiteralPath $setup
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notlike 'CN=BUREL VINCENT*') {
        throw 'Windows could not verify the VB-Audio installer signature.'
    }
    try {
        $process = Start-Process -FilePath $setup -WorkingDirectory $driverDir -ArgumentList '-i', '-h' -Wait -PassThru -WindowStyle Hidden
        if ($process.ExitCode -notin 0, 3010) {
            throw "VB-CABLE setup exited with code $($process.ExitCode)."
        }
        Write-Information 'VB-CABLE installed. Restart Windows to complete audio driver setup.'
    } finally {
        foreach ($entry in $defaults) {
            $role, $id = $entry -split ' ', 2
            & $audioInfo --set-default $role $id | Out-Null
            if ($LASTEXITCODE -ne 0) {
                Write-Warning "Windows could not restore audio default $id for role $role."
            }
        }
    }
}

[IO.File]::AppendAllText($configFile, "`r`nmicrophone_sink = vb_cable`r`n")
return (!$installed)
