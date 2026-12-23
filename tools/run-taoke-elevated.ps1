$ErrorActionPreference = 'Continue'
$root = 'C:\Program Files (x86)\SNDA\FFXIV'
$log = 'C:\Users\shary\OneDrive\Documents\deepseek-harness\default-workspace\ffxiv-framegen\diag\taoke-elevated.log'
"[$(Get-Date -Format o)] wrapper start; user=$([Security.Principal.WindowsIdentity]::GetCurrent().Name)" | Out-File $log -Encoding utf8
try {
    $launcher = Get-ChildItem $root -Filter '*.exe' | Where-Object { $_.Name -notmatch 'FFXIV|uninst' } | Select-Object -First 1
    "[$(Get-Date -Format o)] launcher=$($launcher.FullName)" | Out-File $log -Append -Encoding utf8
    # Do NOT pipe/redirect stdout: the bundled Python cannot encode the Chinese
    # prompt to the cp932 pipe codec. Feed only stdin, let stdout go to a console.
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $launcher.FullName
    $psi.WorkingDirectory = $root
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $false
    $psi.RedirectStandardError = $false
    $proc = [System.Diagnostics.Process]::Start($psi)
    $proc.StandardInput.WriteLine('1')
    $proc.StandardInput.Flush()
    "[$(Get-Date -Format o)] sent option 1 to pid $($proc.Id)" | Out-File $log -Append -Encoding utf8
    $proc.WaitForExit()
    "[$(Get-Date -Format o)] launcher exit=$($proc.ExitCode)" | Out-File $log -Append -Encoding utf8
} catch {
    "[$(Get-Date -Format o)] error: $($_.Exception.Message)" | Out-File $log -Append -Encoding utf8
}
"[$(Get-Date -Format o)] wrapper end" | Out-File $log -Append -Encoding utf8
Start-Sleep -Seconds 2
