[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidateSet('Install', 'Remove')]
    [string] $Action
)

$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator) -or ![Environment]::Is64BitProcess) {
    throw 'Run this development registration from elevated 64-bit Windows PowerShell.'
}
if (Get-Process SLDWORKS -ErrorAction SilentlyContinue) {
    throw 'Close SOLIDWORKS before changing the development add-in registration.'
}

$destination = Join-Path $env:ProgramW6432 'TrackpadCAD\SolidWorks'
$assemblyName = 'TrackpadCAD.SolidWorks.dll'
$bridgeName = 'trackpad-navigation.dll'
$assembly = Join-Path $destination $assemblyName
$bridge = Join-Path $destination $bridgeName
$regasm = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\RegAsm.exe'
$guid = '{B144E3E1-8D6D-4AD5-8E22-E08989171609}'
$addinKey = "HKLM:\SOFTWARE\SolidWorks\AddIns\$guid"

function Invoke-AssemblyRegistration([string] $operation) {
    $arguments = '"' + $assembly + '" ' + $operation
    $process = Start-Process -FilePath $regasm -ArgumentList $arguments -NoNewWindow -Wait -PassThru
    if ($process.ExitCode -ne 0) { throw "RegAsm returned $($process.ExitCode)." }
}

if ($Action -eq 'Remove') {
    if (Test-Path -LiteralPath $assembly) {
        Invoke-AssemblyRegistration /unregister
    }
    if (Test-Path -LiteralPath $addinKey) { Remove-Item -LiteralPath $addinKey }
    foreach ($file in $assembly, $bridge) {
        if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    }
    if ((Test-Path -LiteralPath $destination) -and !(Get-ChildItem -LiteralPath $destination -Force)) {
        Remove-Item -LiteralPath $destination
    }
    return
}

$sourceAssembly = Join-Path $PSScriptRoot $assemblyName
$sourceBridge = Join-Path $PSScriptRoot $bridgeName
if (!(Test-Path -LiteralPath $sourceAssembly -PathType Leaf) -or
    !(Test-Path -LiteralPath $sourceBridge -PathType Leaf)) {
    throw 'Build and stage the SOLIDWORKS package before installing.'
}

# The machine-wide COM registration should refer to files protected by Program Files ACLs.
New-Item -Path $destination -ItemType Directory -Force | Out-Null
Copy-Item -LiteralPath $sourceAssembly, $sourceBridge -Destination $destination
Invoke-AssemblyRegistration /codebase
New-Item -Path $addinKey -Force | Out-Null
Set-Item -LiteralPath $addinKey -Value 0 -Type DWord
New-ItemProperty -LiteralPath $addinKey -Name Title -Value 'TrackpadCAD (Development)' -Force | Out-Null
New-ItemProperty -LiteralPath $addinKey -Name Description -Value 'Precision Touchpad navigation for SOLIDWORKS' -Force | Out-Null
