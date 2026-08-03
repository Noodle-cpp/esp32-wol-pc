# Пошаговая проверка контура ESP32 WoL
# Заполните переменные и запускайте блоки по очереди.

$WebhookUrl = "https://esp32-wol-webhook.YOUR_SUBDOMAIN.workers.dev/wol"
$Token      = "YOUR_WEBHOOK_TOKEN"
$EspIp      = "192.168.3.XX"   # IP ESP после wifi_ok в Serial

Write-Host "`n=== STAGE A: Webhook -> MQTT ===" -ForegroundColor Cyan
try {
  $r = Invoke-RestMethod "$WebhookUrl?token=$Token"
  $r | ConvertTo-Json -Depth 6
  if ($r.ok) { Write-Host "OK: mqtt_published" -ForegroundColor Green }
  else { Write-Host "FAIL: смотрите stages" -ForegroundColor Red }
} catch {
  Write-Host "FAIL webhook: $_" -ForegroundColor Red
}

Write-Host "`n=== STAGE B: ESP local status ===" -ForegroundColor Cyan
try {
  $s = Invoke-RestMethod "http://$EspIp/status"
  $s | ConvertTo-Json -Depth 6
  Write-Host ("stage={0} mqtt={1}" -f $s.stage, $s.mqtt) -ForegroundColor Yellow
} catch {
  Write-Host "FAIL ESP HTTP (плата не в LAN или неверный IP): $_" -ForegroundColor Red
}

Write-Host "`n=== STAGE C: Local WoL via ESP (без облака) ===" -ForegroundColor Cyan
$pc = Read-Host "Какой ПК? pc1 или pc2 (Enter = pc1)"
if ([string]::IsNullOrWhiteSpace($pc)) { $pc = "pc1" }
$ans = Read-Host "Отправить WoL ($pc) с ESP сейчас? (y/n)"
if ($ans -eq "y") {
  try {
    Invoke-RestMethod "http://$EspIp/wol?pc=$pc" | ConvertTo-Json -Depth 6
  } catch {
    Write-Host "FAIL local wol: $_" -ForegroundColor Red
  }
}

Write-Host "`nДальше смотрите HiveMQ Web Client: home/pc/status и home/pc/esp/online" -ForegroundColor Cyan
