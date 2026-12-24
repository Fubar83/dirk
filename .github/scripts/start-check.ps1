# Starts each version, waits for its window and closes it.
param([string]$version, [string[]]$names)
foreach ($name in $names) {
  $file = Get-Item "dist/$name"
  if ($file.VersionInfo.ProductVersion -ne $version) { throw "$name says it is version $($file.VersionInfo.ProductVersion)" }
  $p = Start-Process $file.FullName -PassThru
  $null = $p.Handle
  for ($i = 0; $i -lt 60 -and !$p.HasExited -and $p.MainWindowHandle -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 500; $p.Refresh() }
  Start-Sleep 2
  if ($p.HasExited) { throw "$name stopped with code $($p.ExitCode)" }
  if (!$p.CloseMainWindow()) { throw "$name showed no window" }
  if (!$p.WaitForExit(15000)) { $p.Kill(); throw "$name did not close" }
  if ($p.ExitCode) { throw "$name closed with code $($p.ExitCode)" }
  "$name $($file.Length) bytes: starts and closes"
}
