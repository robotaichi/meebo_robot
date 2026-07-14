<#
.SYNOPSIS
  Attach M5 Stack-Chan (CoreS3 / ESP32-S3) to WSL2 via usbipd.
.PARAMETER VidPid
  Target device VID:PID. Default is ESP32-S3 USB JTAG/serial = 303a:1001.
#>
#Requires -RunAsAdministrator
[CmdletBinding()]
param([string]$VidPid = "303a:1001")

$ErrorActionPreference = "Stop"
if (-not (Get-Command usbipd -ErrorAction SilentlyContinue)) {
  Write-Error "usbipd not found. Run 'winget install usbipd' in an admin PowerShell."
  exit 1
}
$line = (usbipd list) | Select-String -SimpleMatch $VidPid | Select-Object -First 1
if (-not $line) {
  Write-Error "Device ($VidPid) not found. Connect the CoreS3 over USB and retry."
  exit 1
}
$busid = ($line.ToString().Trim() -split '\s+')[0]
Write-Host "[attach-stackchan] device $VidPid -> BUSID $busid"
$ErrorActionPreference = "Continue"
& usbipd bind --busid $busid 2>$null
Write-Host "[attach-stackchan] attaching to WSL (--auto-attach). Ctrl-C to stop."
& usbipd attach --wsl --busid $busid --auto-attach
