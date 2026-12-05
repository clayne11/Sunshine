BeforeAll {
    $scripts = Join-Path $PSScriptRoot '..\..\src_assets\windows\misc'
}

Describe 'Windows driver setup' {
    BeforeEach {
        $installDir = Join-Path $TestDrive 'sunshine'
        $configDir = Join-Path $installDir 'config'
        New-Item -Path $configDir -ItemType Directory -Force | Out-Null
        $configFile = Join-Path $configDir 'sunshine.conf'
        Set-Content -LiteralPath $configFile -Value ''
    }

    It 'reuses a ready SudoVDA driver and seeds its setting only once' {
        Mock Get-PnpDevice { [pscustomobject]@{ Status = 'OK'; InstanceId = 'display' } }
        Mock Get-PnpDeviceProperty {
            if ($KeyName -eq 'DEVPKEY_Device_HardwareIds') {
                return [pscustomobject]@{ Data = @('Root\SudoMaker\SudoVDA') }
            }
            [pscustomobject]@{ Data = '1.10.9.289' }
        }
        & (Join-Path $scripts 'install-sudovda.ps1') -InstallDir $installDir
        & (Join-Path $scripts 'install-sudovda.ps1') -InstallDir $installDir
        @(Select-String -LiteralPath $configFile -Pattern '^virtual_display = enabled$').Count | Should -Be 1
    }

    It 'preserves an explicitly disabled virtual display setting' {
        Mock Get-PnpDevice { [pscustomobject]@{ Status = 'OK'; InstanceId = 'display' } }
        Mock Get-PnpDeviceProperty {
            if ($KeyName -eq 'DEVPKEY_Device_HardwareIds') {
                return [pscustomobject]@{ Data = @('Root\SudoMaker\SudoVDA') }
            }
            [pscustomobject]@{ Data = '1.10.9.289' }
        }
        Set-Content -LiteralPath $configFile -Value 'virtual_display = disabled'
        & (Join-Path $scripts 'install-sudovda.ps1') -InstallDir $installDir
        (Get-Content -LiteralPath $configFile -Raw).Trim() | Should -Be 'virtual_display = disabled'
    }

    It 'reuses VB-CABLE without requesting a restart' {
        Mock Get-PnpDevice { [pscustomobject]@{ Status = 'OK'; InstanceId = 'audio' } }
        Mock Get-PnpDeviceProperty { [pscustomobject]@{ Data = @('VBAudioVACWDM') } }
        (& (Join-Path $scripts 'install-vb-cable.ps1') -InstallDir $installDir) | Should -BeFalse
        (Get-Content -LiteralPath $configFile -Raw).Trim() | Should -Be 'microphone_sink = vb_cable'
    }

    It 'preserves an existing microphone route' {
        Mock Get-PnpDevice { throw 'A configured microphone route should skip driver setup.' }
        Set-Content -LiteralPath $configFile -Value 'microphone_sink = custom-endpoint'
        (& (Join-Path $scripts 'install-vb-cable.ps1') -InstallDir $installDir) | Should -BeFalse
        (Get-Content -LiteralPath $configFile -Raw).Trim() | Should -Be 'microphone_sink = custom-endpoint'
    }
}
