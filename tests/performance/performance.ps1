param(
    [ValidateRange(1, 20)]
    [int]$Runs = 5
)

$ErrorActionPreference = 'Stop'
$performanceRoot = $PSScriptRoot
$repoRoot = Split-Path -Parent (Split-Path -Parent $performanceRoot)
$localElvm = Join-Path $repoRoot 'compiler\elvm.exe'
if (Test-Path -LiteralPath $localElvm) {
    $elvm = $localElvm
} else {
    $elvm = (Get-Command elvm -ErrorAction Stop).Source
}
$python = (Get-Command py -ErrorAction Stop).Source
$node = (Get-Command node -ErrorAction Stop).Source
$gcc = (Get-Command gcc -ErrorAction Stop).Source

function Invoke-TimedProcess {
    param(
        [string]$FileName,
        [string]$Arguments,
        [string]$WorkingDirectory
    )

    $startInfo = New-Object System.Diagnostics.ProcessStartInfo
    $startInfo.FileName = $FileName
    $startInfo.Arguments = $Arguments
    $startInfo.WorkingDirectory = $WorkingDirectory
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true

    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $startInfo
    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    if (-not $process.Start()) {
        throw "Failed to start $FileName"
    }
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $peakWorkingSet = [long]0

    while (-not $process.HasExited) {
        $process.Refresh()
        if ($process.PeakWorkingSet64 -gt $peakWorkingSet) {
            $peakWorkingSet = $process.PeakWorkingSet64
        }
        Start-Sleep -Milliseconds 5
    }
    $timer.Stop()
    $process.Refresh()
    if ($process.PeakWorkingSet64 -gt $peakWorkingSet) {
        $peakWorkingSet = $process.PeakWorkingSet64
    }

    $stdout = $stdoutTask.GetAwaiter().GetResult().Trim()
    $stderr = $stderrTask.GetAwaiter().GetResult().Trim()
    $cpuSeconds = $process.TotalProcessorTime.TotalSeconds
    $exitCode = $process.ExitCode
    $process.Dispose()

    if ($exitCode -ne 0) {
        throw "$FileName exited with code $exitCode. $stderr"
    }

    return [pscustomobject]@{
        Output = $stdout
        WallSeconds = $timer.Elapsed.TotalSeconds
        CpuSeconds = $cpuSeconds
        PeakMiB = $peakWorkingSet / 1MB
    }
}

$workloads = Get-ChildItem -LiteralPath $performanceRoot -Directory | Sort-Object Name
if ($workloads.Count -lt 10) {
    throw "Expected at least 10 workload directories; found $($workloads.Count)."
}

foreach ($workload in $workloads) {
    $elSources = @(Get-ChildItem -LiteralPath $workload.FullName -Filter '*.ell' -File)
    if ($elSources.Count -ne 1) {
        throw "Expected exactly one .ell workload in '$($workload.FullName)'."
    }
    $name = [System.IO.Path]::GetFileNameWithoutExtension($elSources[0].Name)
    $nativeProgram = Join-Path $env:TEMP "ellang-$name-$PID.exe"
    try {
        $cSource = Join-Path $workload.FullName "$name.c"
        & $gcc -O2 -std=c99 $cSource -o $nativeProgram
        if ($LASTEXITCODE -ne 0) {
            throw "gcc failed for '$($workload.Name)' with exit code $LASTEXITCODE"
        }

        $benchmarks = @(
            @{ Language = 'El (ELVM)'; File = $elvm; Args = "$name.ell" }
            @{ Language = 'C (gcc -O2)'; File = $nativeProgram; Args = '' }
            @{ Language = 'Python'; File = $python; Args = "$name.py" }
            @{ Language = 'JavaScript (Node.js)'; File = $node; Args = "$name.js" }
        )

        $referenceOutput = $null
        foreach ($benchmark in $benchmarks) {
            $results = @()
            for ($run = 1; $run -le $Runs; $run++) {
                $result = Invoke-TimedProcess -FileName $benchmark.File `
                    -Arguments $benchmark.Args -WorkingDirectory $workload.FullName
                if ($null -eq $referenceOutput) {
                    $referenceOutput = $result.Output
                }
                elseif ($result.Output -ne $referenceOutput) {
                    throw "$($workload.Name)/$($benchmark.Language) returned '$($result.Output)'; expected '$referenceOutput'."
                }
                $results += $result
            }

            $best = $results | Sort-Object WallSeconds | Select-Object -First 1
            [pscustomobject]@{
                Workload = $workload.Name
                Language = $benchmark.Language
                Runs = $Runs
                BestWallSeconds = $best.WallSeconds
                CpuSeconds = $best.CpuSeconds
                PeakMiB = $best.PeakMiB
                Output = $referenceOutput
            }
        }
    }
    finally {
        if (Test-Path -LiteralPath $nativeProgram) {
            Remove-Item -LiteralPath $nativeProgram
        }
    }
}
