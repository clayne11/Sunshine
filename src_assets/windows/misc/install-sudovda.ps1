param(
    [Parameter(Mandatory = $true)]
    [string]$InstallDir
)

$ErrorActionPreference = 'Stop'
$hardwareId = 'Root\SudoMaker\SudoVDA'
$minimumVersion = [version]'1.10.9.289'
$driverDir = Join-Path $InstallDir 'drivers\sudovda'

function Find-SudoVda {
    Get-PnpDevice -PresentOnly -Class Display -ErrorAction SilentlyContinue | Where-Object {
        $ids = Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue
        $ids.Data -contains $hardwareId
    } | Sort-Object { $_.Status -ne 'OK' } | Select-Object -First 1
}

function Test-SudoVdaReady($device) {
    if (!$device -or $device.Status -ne 'OK') {
        return $false
    }
    $driver = Get-PnpDeviceProperty -InstanceId $device.InstanceId -KeyName DEVPKEY_Device_DriverVersion
    return [version]$driver.Data -ge $minimumVersion
}

function Invoke-Checked([string]$Command, [string[]]$Arguments) {
    & $Command @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Command exited with code $LASTEXITCODE"
    }
}

$device = Find-SudoVda
if (!(Test-SudoVdaReady $device)) {
    # Keep the vendor's unmodified signed package together and validate it before elevation-sensitive work.
    $expected = @{
        'SudoVDA.inf' = 'AD69AC682756F0CF339B081FAC7E6E8159FDF2CA01CA69DF8945C7246C286925'
        'SudoVDA.dll' = '47EE263CB5DE9382C6630A2D7F3DAFEC4A49419F953BEEC869CA5DD0C460FF63'
        'sudovda.cat' = '2F9189DE5604BEC9D86F51640CC540639E394D9AD0F8E689129375E95F2D22F8'
        'sudovda.cer' = '6ACCDCD519F6179D967DB4EAA20ECF25A732BA30E87F4CFFEBC768B2C13C9007'
        'nefconc.exe' = '9DBA1F1A9E2B21843C4A0CA6C6FFA9E747250DD6E42C8C14325CA069AD43EA8F'
    }
    foreach ($name in $expected.Keys) {
        if ((Get-FileHash -LiteralPath (Join-Path $driverDir $name) -Algorithm SHA256).Hash -ne $expected[$name]) {
            throw "The bundled SudoVDA file $name did not match its expected hash."
        }
    }

    $certificatePath = Join-Path $driverDir 'sudovda.cer'
    $certificate = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($certificatePath)
    if ($certificate.NotAfter -le (Get-Date) -or $certificate.NotBefore -gt (Get-Date)) {
        throw 'The bundled SudoVDA signing certificate is outside its validity period.'
    }
    foreach ($store in 'Root', 'TrustedPublisher') {
        if (!(Test-Path "Cert:\LocalMachine\$store\$($certificate.Thumbprint)")) {
            Import-Certificate -FilePath $certificatePath -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        }
    }

    $tool = Join-Path $driverDir 'nefconc.exe'
    if (!$device) {
        Invoke-Checked $tool @('--create-device-node', '--class-name', 'Display', '--class-guid',
            '4D36E968-E325-11CE-BFC1-08002BE10318', '--hardware-id', $hardwareId)
    }
    Invoke-Checked $tool @('--install-driver', '--inf-path', (Join-Path $driverDir 'SudoVDA.inf'))
    $deadline = (Get-Date).AddSeconds(20)
    do {
        $device = Find-SudoVda
        if (Test-SudoVdaReady $device) {
            break
        }
        Start-Sleep -Milliseconds 500
    } while ((Get-Date) -lt $deadline)
    if (!(Test-SudoVdaReady $device)) {
        throw 'Windows did not report the SudoMaker Virtual Display Adapter ready.'
    }
}

$configDir = Join-Path $InstallDir 'config'
$configFile = Join-Path $configDir 'sunshine.conf'
New-Item -Path $configDir -ItemType Directory -Force | Out-Null
$settings = if (Test-Path -LiteralPath $configFile) { [IO.File]::ReadAllText($configFile) } else { '' }
if ($settings -notmatch '(?m)^\s*virtual_display\s*=') {
    [IO.File]::AppendAllText($configFile, "`r`nvirtual_display = enabled`r`n")
}
Write-Output 'SudoVDA is ready for Sunshine virtual displays.'
