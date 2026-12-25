param(
  [Parameter(Mandatory = $true)] [string] $Dll,
  [Parameter(Mandatory = $false)] [string] $Output = ""
)

$ErrorActionPreference = "Stop"
$dllPath = [System.IO.Path]::GetFullPath($Dll)
if (-not (Test-Path -LiteralPath $dllPath -PathType Leaf)) {
  throw "Native plugin library was not found: $Dll"
}
if ([string]::IsNullOrWhiteSpace($Output)) {
  $Output = Join-Path (Split-Path -Parent $dllPath) ((Split-Path -LeafBase $dllPath) + "-upload" + [System.IO.Path]::GetExtension($dllPath))
}
$outputPath = [System.IO.Path]::GetFullPath($Output)
if ([System.IO.Path]::GetExtension($outputPath) -eq "") {
  $outputPath += [System.IO.Path]::GetExtension($dllPath)
}
Copy-Item -LiteralPath $dllPath -Destination $outputPath -Force
Write-Host "Created uploadable native plugin package $outputPath"
