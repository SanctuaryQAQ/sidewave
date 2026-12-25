$ErrorActionPreference='Stop'
$root=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$framework=Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319'
$core=@('System.dll','System.Core.dll','System.Security.dll','System.Web.Extensions.dll')
$automation=@('WPF\UIAutomationClient.dll','WPF\UIAutomationTypes.dll','WPF\WindowsBase.dll')
$session=@('Core.cs','Sessions.cs','FullChainLatency.cs','PointerSpeed.cs')
# Each program: application sources it shares, framework references.
$programs=[ordered]@{
 ProtocolTests=@($session,$core)
 TwoMachineTests=@($session,$core)
 TwoMachineMatrix=@($session,$core)
 AdaptiveBitrateTests=@(@('Core.cs'),$core)
 DiscoveryTests=@(@('Core.cs'),$core)
 PrimaryDisplayProbe=@(@('Core.cs'),$core)
 PairCodeProbe=@(@(),$automation)
 GuiProbe=@(@(),(@('System.Drawing.dll')+$automation))
 GuiActions=@(@(),$automation)
 HostCursorProbe=@(@(),@('System.Windows.Forms.dll','System.Drawing.dll'))
 ClientCursorProbe=@(@(),@())
 StatusProbe=@(@(),@())
}
foreach($name in $programs.Keys){
 $sources,$references=$programs[$name]
 $arguments=@('/nologo','/target:winexe','/platform:x64','/optimize+',"/out:$(Join-Path $root "build\bin\$name.exe")")
 $arguments+=@($references|ForEach-Object {"/reference:$(Join-Path $framework $_)"})
 $arguments+=@($sources|ForEach-Object {Join-Path $root "src\$_"})
 & (Join-Path $framework 'csc.exe') @arguments (Join-Path $PSScriptRoot "$name.cs")
 if($LASTEXITCODE){throw "$name build failed"}
}
