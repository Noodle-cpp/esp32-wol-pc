<#
.SYNOPSIS
  Выставляет все secrets Cloudflare Worker из одного файла (вместо пяти npx wrangler secret put).

.EXAMPLE
  copy cloudflare-worker\secrets.env.example cloudflare-worker\secrets.env
  # отредактируйте secrets.env
  .\tools\set-worker-secrets.ps1
#>

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$workerDir = Join-Path $root "cloudflare-worker"
$envFile = Join-Path $workerDir "secrets.env"

if (-not (Test-Path $envFile)) {
  Write-Host "Нет файла: $envFile"
  Write-Host "Скопируйте secrets.env.example → secrets.env и заполните значения."
  exit 1
}

function Read-EnvFile([string]$path) {
  $map = @{}
  Get-Content -Path $path -Encoding UTF8 | ForEach-Object {
    $line = $_.Trim()
    if (-not $line -or $line.StartsWith("#")) { return }
    $idx = $line.IndexOf("=")
    if ($idx -lt 1) { return }
    $key = $line.Substring(0, $idx).Trim()
    $val = $line.Substring($idx + 1).Trim()
    if (($val.StartsWith('"') -and $val.EndsWith('"')) -or ($val.StartsWith("'") -and $val.EndsWith("'"))) {
      $val = $val.Substring(1, $val.Length - 2)
    }
    $map[$key] = $val
  }
  return $map
}

$required = @("WEBHOOK_TOKEN", "MQTT_HOST", "MQTT_USER", "MQTT_PASSWORD")
$optional = @("MQTT_TOPIC", "MQTT_ONLINE_TOPIC")
$vars = Read-EnvFile $envFile

foreach ($k in $required) {
  if (-not $vars.ContainsKey($k) -or [string]::IsNullOrWhiteSpace($vars[$k]) -or $vars[$k] -match "^replace-with|^your-|^xxxx\.") {
    Write-Host "Заполните корректное значение для $k в secrets.env"
    exit 1
  }
}

Push-Location $workerDir
try {
  foreach ($k in ($required + $optional)) {
    if (-not $vars.ContainsKey($k) -or [string]::IsNullOrWhiteSpace($vars[$k])) { continue }
    Write-Host "→ wrangler secret put $k"
    $vars[$k] | npx --yes wrangler secret put $k
    if ($LASTEXITCODE -ne 0) {
      throw "wrangler secret put $k failed (exit $LASTEXITCODE)"
    }
  }
  Write-Host ""
  Write-Host "Готово. При необходимости: npx wrangler deploy"
  Write-Host "Навыки Алисы:"
  Write-Host "  .../wol?token=WEBHOOK_TOKEN&pc=pc2  → Включить компьютер"
  Write-Host "  .../wol?token=WEBHOOK_TOKEN&pc=pc1  → Включить второй компьютер"
}
finally {
  Pop-Location
}
