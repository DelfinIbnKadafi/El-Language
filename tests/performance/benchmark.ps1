param(
    [ValidateRange(1, 20)]
    [int]$Runs = 5
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$repoRoot = Split-Path -Parent $root
$localElvm = Join-Path $repoRoot 'compiler\elvm.exe'
if (Test-Path -LiteralPath $localElvm) {
    $elvm = $localElvm
} else {
    $elvm = (Get-Command elvm -ErrorAction Stop).Source
}
$python = (Get-Command py -ErrorAction Stop).Source
$node = (Get-Command node -ErrorAction Stop).Source
$gcc = (Get-Command gcc -ErrorAction Stop).Source
$nativeProgram = Join-Path $env:TEMP "ellang-benchmark-$PID.exe"

function Invoke-TimedProcess {
    param(
        [string]$FileName,
        [string]$Arguments
    )

    $startInfo = New-Object System.Diagnostics.ProcessStartInfo
    $startInfo.FileName = $FileName
    $startInfo.Arguments = $Arguments
    $startInfo.WorkingDirectory = $root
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
        CpuPercent = 100 * $cpuSeconds / $timer.Elapsed.TotalSeconds
        PeakMiB = $peakWorkingSet / 1MB
    }
}

function Get-Median {
    param([double[]]$Values)
    $sorted = @($Values | Sort-Object)
    return $sorted[[int][math]::Floor($sorted.Count / 2)]
}

try {
    & $gcc -O2 -std=c99 (Join-Path $PSScriptRoot 'performance.c') -o $nativeProgram
    if ($LASTEXITCODE -ne 0) {
        throw "gcc failed with exit code $LASTEXITCODE"
    }

    $benchmarks = @(
        @{ Name = 'El (ELVM)'; File = $elvm; Args = 'performance\performance.ell' }
        @{ Name = 'C (gcc -O2)'; File = $nativeProgram; Args = '' }
        @{ Name = 'Python'; File = $python; Args = 'performance\performance.py' }
        @{ Name = 'JavaScript (Node.js)'; File = $node; Args = 'performance\performance.js' }
    )

    $referenceOutput = $null
    foreach ($benchmark in $benchmarks) {
        $results = @()
        for ($run = 1; $run -le $Runs; $run++) {
            $result = Invoke-TimedProcess -FileName $benchmark.File -Arguments $benchmark.Args
            if ($null -eq $referenceOutput) {
                $referenceOutput = $result.Output
            }
            elseif ($result.Output -ne $referenceOutput) {
                throw "$($benchmark.Name) returned '$($result.Output)'; expected '$referenceOutput'."
            }
            $results += $result
        }

        [pscustomobject]@{
            Language = $benchmark.Name
            Runs = $Runs
            MedianWallSeconds = Get-Median @($results | ForEach-Object { $_.WallSeconds })
            MedianCpuSeconds = Get-Median @($results | ForEach-Object { $_.CpuSeconds })
            MedianCpuPercent = Get-Median @($results | ForEach-Object { $_.CpuPercent })
            MedianPeakMiB = Get-Median @($results | ForEach-Object { $_.PeakMiB })
            Output = $referenceOutput
        }
    }
}
finally {
    if (Test-Path -LiteralPath $nativeProgram) {
        Remove-Item -LiteralPath $nativeProgram
    }
}

