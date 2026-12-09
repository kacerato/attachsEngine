# Medição do renderer portátil (astra_desktop) no Windows, 12/2026.
#
# Compila o alvo astra_desktop no build host existente (LLVM-MinGW), monta os assets
# das cenas com assemble-desktop-assets.py e roda cada configuração intercalada com
# um controle, como measure-feature-ab.ps1 faz no POCO. Cada rodada grava o JSON do
# próprio astra_desktop (intervalo entre quadros, CPU do drawFrame, GPU por passe)
# e o resumo final compara média/p95/p99 contra o controle.
#
# Exemplo (A/B do D16 e da apresentação a 120 Hz):
#   tools/measure-desktop-renderer.ps1 -OutputDirectory build/desktop-ab `
#     -Configurations 'd32=--shadow-d16 off','fifo=--present fifo','drs-off=--drs off'
param(
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [string[]]$Configurations=@(),
    [string[]]$Scenes=@('dirt_road','ocean'),
    [string]$BuildDirectory='build/editor-host',
    [string]$AssetsDirectory='build/desktop-assets',
    [string]$ControlName='base',
    [string]$ControlArguments='',
    [int]$Width=1920,
    [int]$Height=1080,
    [int]$TargetHz=120,
    [int]$Frames=1800,
    [int]$Warmup=240,
    [int]$ControlEvery=3,
    [switch]$GameplayCamera,
    [switch]$SkipBuild
)
$ErrorActionPreference='Stop'
$repository=Split-Path $PSScriptRoot -Parent
if(![IO.Path]::IsPathRooted($BuildDirectory)) { $BuildDirectory=Join-Path $repository $BuildDirectory }
if(![IO.Path]::IsPathRooted($AssetsDirectory)) { $AssetsDirectory=Join-Path $repository $AssetsDirectory }
if(![IO.Path]::IsPathRooted($OutputDirectory)) { $OutputDirectory=Join-Path $repository $OutputDirectory }
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

if(!$SkipBuild) {
    if(!(Test-Path (Join-Path $BuildDirectory 'CMakeCache.txt'))) { throw "Configure primeiro o build host em $BuildDirectory." }
    # Reconfigura para o CMake achar o loader (Vulkan SDK) ou gerar a importação pelo .def.
    & cmake $BuildDirectory | Out-Null
    if($LASTEXITCODE -ne 0) { throw 'cmake falhou.' }
    & cmake --build $BuildDirectory --target astra_desktop
    if($LASTEXITCODE -ne 0) { throw 'astra_desktop não compilou; veja docs/validacao/renderer-portatil-2026-12-09/README.md.' }
}
$exe=Join-Path $BuildDirectory 'astra_desktop.exe'
if(!(Test-Path $exe)) { throw "$exe não existe (o CMake omite o alvo sem loader Vulkan)." }

& python (Join-Path $PSScriptRoot 'assemble-desktop-assets.py') --out $AssetsDirectory --scenes ($Scenes -join ',')
if($LASTEXITCODE -ne 0) { throw 'Montagem dos assets falhou (git lfs pull?).' }

$plan=New-Object System.Collections.Generic.List[string]
$control="$ControlName=$ControlArguments"
$plan.Add($control)
for($i=0;$i -lt $Configurations.Count;++$i) {
    $plan.Add($Configurations[$i])
    if((($i+1) % $ControlEvery) -eq 0 -or $i -eq $Configurations.Count-1) { $plan.Add($control) }
}

$rows=New-Object System.Collections.Generic.List[object]
foreach($scene in $Scenes) {
    for($step=0;$step -lt $plan.Count;++$step) {
        $name,$arguments=$plan[$step].Split('=',2)
        $report=Join-Path $OutputDirectory ('{0}-{1:00}-{2}.json' -f $scene,($step+1),$name)
        $log=[IO.Path]::ChangeExtension($report,'.log')
        $argv=@('--assets',$AssetsDirectory,'--scene',$scene,'--width',$Width,'--height',$Height,
                '--target-hz',$TargetHz,'--frames',$Frames,'--warmup',$Warmup,'--report',$report)
        if($GameplayCamera) { $argv+='--gameplay-camera' }
        if($arguments) { $argv+=@($arguments.Split(' ',[StringSplitOptions]::RemoveEmptyEntries)) }
        # Retomável: rodada com JSON já gravado não roda de novo.
        if(!(Test-Path $report)) {
            & $exe @argv 2>&1 | Set-Content $log
            if($LASTEXITCODE -ne 0 -or !(Test-Path $report)) { throw "Rodada $scene/$name falhou; veja $log." }
        }
        $data=Get-Content $report -Raw | ConvertFrom-Json
        $rows.Add([pscustomobject]@{
            scene=$scene; step=$step+1; name=$name; present=$data.present; shadow=$data.shadow_depth
            render=('{0}x{1}' -f $data.render[0],$data.render[1])
            fps=[math]::Round(1000.0/[math]::Max($data.interval_ms.mean,0.001),1)
            interval_p95=[math]::Round($data.interval_ms.p95,3); interval_p99=[math]::Round($data.interval_ms.p99,3)
            cpu_mean=[math]::Round($data.cpu_draw_frame_ms.mean,3); gpu_mean=[math]::Round($data.gpu_frame_ms.mean,3)
            gpu_p95=[math]::Round($data.gpu_frame_ms.p95,3)
        })
    }
}
$rows | Format-Table -AutoSize | Out-String | Write-Output
$rows | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $OutputDirectory 'summary.json')

# Orçamento de 120 Hz: 8,33 ms. O controle precisa caber com folga no p95 da GPU.
$budget=1000.0/$TargetHz
foreach($row in $rows | Where-Object name -eq $ControlName) {
    if($row.gpu_p95 -gt $budget) {
        Write-Warning ('{0}: GPU p95 {1} ms acima do quadro de {2:F2} ms a {3} Hz.' -f $row.scene,$row.gpu_p95,$budget,$TargetHz)
    }
}
