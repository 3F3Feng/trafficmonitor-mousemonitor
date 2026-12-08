param(
  [Parameter(Mandatory=$true)][string]$Name,
  [Parameter(Mandatory=$true)][string]$Exe,
  [string]$Args = '',
  [string]$WorkDir = 'C:\Users\zsfzs'
)
$ErrorActionPreference = 'Stop'
$log = 'C:\Users\zsfzs\run.log'
function L($m) { "$(Get-Date -f 'HH:mm:ss.fff')  $m" | Add-Content -Path $log -Encoding UTF8 }

try {
  $user = (Get-CimInstance Win32_ComputerSystem).UserName        # ZSFZS-PC\zsfzs
  if (-not $user) { $user = "$env:COMPUTERNAME\zsfzs" }
  if ([string]::IsNullOrEmpty($Args)) {
    $action = New-ScheduledTaskAction -Execute $Exe -WorkingDirectory $WorkDir
  } else {
    $action = New-ScheduledTaskAction -Execute $Exe -Argument $Args -WorkingDirectory $WorkDir
  }
  $principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Highest
  $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances Parallel
  Register-ScheduledTask -TaskName $Name -Action $action -Principal $principal -Settings $settings -Force | Out-Null
  Start-ScheduledTask -TaskName $Name
  Start-Sleep -Milliseconds 1200
  $info = Get-ScheduledTaskInfo -TaskName $Name
  $procs = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $Exe } | Select-Object Id,SessionId,ProcessName
  L ("task=$Name user=$user lastResult=" + $info.LastTaskResult + " procs=" + (($procs | ForEach-Object { "$($_.ProcessName)#$($_.Id)s$($_.SessionId)" }) -join ','))
} catch {
  L ("ERROR task=$Name " + $_.Exception.Message)
}
