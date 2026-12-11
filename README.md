# ESP32-S3 + MQTT + Алиса → Wake-on-LAN

Готовый контур без туннеля в дом: Алиса бьёт в Cloudflare Worker, Worker публикует в HiveMQ, ESP32 получает команду и шлёт WoL.

```text
Алиса → Яндекс.Диалоги → Cloudflare Worker (/wol?token=...&pc=pc1|pc2)
                              → MQTT publish home/pc/cmd = pc1|pc2
                                   → ESP32-S3 (подписан)
                                        → magic packet → MAC ПК
```

Два навыка (сразу включают ПК и закрывают сессию):

| Навык | MAC | Webhook |
|---|---|---|
| **Включить компьютер** | `74:56:3C:35:01:A2` | `.../wol?token=…&pc=pc2` |
| **Включить второй компьютер** | `34:5A:60:BF:26:6D` | `.../wol?token=…&pc=pc1` |

Страница ESP в LAN (по приоритету):

1. **http://&lt;IP&gt;/** — IP в Serial (`======== HTTP ========`) и в HiveMQ топике `home/pc/esp/ip`
2. **http://esp32-wol/** — NetBIOS (часто работает на Windows)
3. **http://esp32-wol.local/** — mDNS (на Windows часто **не** резолвится без [Bonjour](https://support.apple.com/kb/DL999); на Mac/iPhone обычно ок)

---

<img width="2252" height="6096" alt="noodle-cpp-esp32-wol-pc-diagram" src="https://github.com/user-attachments/assets/7f912c51-71aa-4316-9829-f1771da16b9d" />

---

## 0. HiveMQ из России без VPN?

**Обычно да.** HiveMQ Cloud Serverless крутится на AWS, отдельной блокировки «для РФ» нет.

Если ESP не коннектится к `:8883`:

1. С телефона/ПК без VPN откройте [HiveMQ Cloud](https://console.hivemq.cloud/) и Web Client — если UI открывается, DNS/HTTPS живы.
2. Проверьте исходящий **TCP 8883** (иногда режет корпоративный/мобильный Wi‑Fi).
3. В Serial Monitor смотрите `mqtt_fail state=...` (см. таблицу ниже).
4. Запасной брокер: [EMQX Cloud Serverless](https://www.emqx.com/en/cloud) — в настройках ESP / Worker меняются host/user/pass/port.

Карту не требуют на тарифе **Serverless Free** (до ~100 соединений).

---

## 1. HiveMQ Cloud

1. Регистрация: https://console.hivemq.cloud/
2. Create **Serverless** cluster.
3. **Access Management** → создайте двух пользователей:
   - `esp32_wol` / пароль — для платы
   - `webhook_pub` / пароль — для Cloudflare Worker
4. Скопируйте hostname вида `xxxxxxxx.s1.eu.hivemq.cloud`.
5. В Web Client подпишитесь на:
   - `home/pc/#`

---

## 2. Прошивка ESP32 (Arduino IDE)

### Плата
- Board: **ESP32S3 Dev Module**
- Flash Size: **16MB (128Mb)**
- PSRAM: **OPI PSRAM** (если не стартует — попробуйте QSPI)
- USB CDC On Boot: **Enabled**
- Upload Speed: 921600 (или ниже при ошибках)

### Библиотека
Library Manager → **PubSubClient** (Nick O'Leary)

### Конфиг

Вариант A — веб-UI (предпочтительно):

1. Залейте прошивку. Если Wi‑Fi ещё не задан (или 3 неудачных подключения) — SoftAP **`ESP32-WoL-Setup`**.
2. Подключитесь к AP с телефона → **http://192.168.4.1/config**
3. Заполните Wi‑Fi, MQTT, MAC/IP ПК, hostname → «Сохранить и перезагрузить».
4. В домашней сети смотрите IP в Serial или HiveMQ `home/pc/esp/ip`, либо пробуйте `http://esp32-wol/` / `http://esp32-wol.local/`.

Вариант B — `config.h` как дефолты:

```text
wol_mqtt/config.h.example  →  скопировать как wol_mqtt/config.h
```

Значения из `config.h` используются, пока в NVS ничего не сохранено. После сохранения через `/config` приоритет у NVS. Сброс: `/reset-config`.

Откройте `wol_mqtt/wol_mqtt.ino`, загрузите, Serial Monitor **115200**.

### Локальная проверка
1. В Serial: `wifi_ok` → `mqtt_ok`, строка `[mDNS] http://esp32-wol.local/`.
2. Браузер: `http://esp32-wol.local/` — статус, IP, кнопки WoL, ссылка «Настройки».
3. `http://esp32-wol.local/wol?pc=pc2`
4. HiveMQ Web Client: publish `home/pc/cmd` → `pc2`.

---

## 3. Cloudflare Worker

Нужны Node.js и аккаунт Cloudflare.

```powershell
cd cloudflare-worker
npx wrangler login
copy secrets.env.example secrets.env
# отредактируйте secrets.env
..\tools\set-worker-secrets.ps1
npx wrangler deploy
```

Скрипт `tools/set-worker-secrets.ps1` заменяет пять ручных `npx wrangler secret put …`.

| Secret | Пример |
|---|---|
| WEBHOOK_TOKEN | длинная случайная строка |
| MQTT_HOST | `xxxx.s1.eu.hivemq.cloud` |
| MQTT_USER | `webhook_pub` |
| MQTT_PASSWORD | пароль пользователя |
| MQTT_TOPIC | `home/pc/cmd` (опционально) |
| MQTT_ONLINE_TOPIC | `home/pc/esp/online` (опционально) |

Тест:

```powershell
curl "https://esp32-wol-webhook.<subdomain>.workers.dev/wol?token=YOUR_TOKEN&pc=pc2"
```

Если ESP offline, Worker делает до **3** publish с паузой **5 с** и пишет об этом в ответе Алисы.

---

## 4. Навыки Алисы (Яндекс.Диалоги)

Создайте **два** навыка. Backend = Webhook URL:

**Включить компьютер** (`pc2`, MAC `74:56…`):

```text
https://esp32-wol-webhook.<subdomain>.workers.dev/wol?token=YOUR_TOKEN&pc=pc2
```

**Включить второй компьютер** (`pc1`, MAC `34:5A…`):

```text
https://esp32-wol-webhook.<subdomain>.workers.dev/wol?token=YOUR_TOKEN&pc=pc1
```

При запуске навыка команда уходит сразу (`end_session: true`), без «скажите включи…».

На колонке (режим разработки): «Алиса, запусти навык Включить компьютер».

Позже можно опубликовать навыки или прикрутить умный дом Яндекса.

### Несколько компьютеров

В настройках ESP / `config.h` два слота `pc1` / `pc2`. MQTT payload = id. Алиса выбирает ПК через `?pc=` в URL навыка.

---

## 5. Подтверждение от ESP (ack)

Worker говорит «Включаю…» **только** если ESP прислал `home/pc/ack` (или status `cmd_received`/`wol_*`) в течение ~1.8 с. Иначе Алиса услышит, что плата не подтвердила, и Worker шлёт ретраи в фоне.

В HiveMQ ACL у пользователя Worker нужны **publish** на `home/pc/cmd` и **subscribe** на:
- `home/pc/esp/online`
- `home/pc/ack`
- `home/pc/status`

---

## 6. Где смотреть, на каком этапе упало

| Этап | Где видно | Ок если… |
|---|---|---|
| 1. Алиса услышала | ответ колонки | навык ответил |
| 2. Webhook | JSON `stages` / `wrangler tail` | `auth` + `mqtt_published` |
| 3. MQTT брокер | HiveMQ `home/pc/cmd` | пришёл `pc1`/`pc2` |
| 4. ESP онлайн | `home/pc/esp/online` | `online` |
| 5. ESP принял | `home/pc/status` + Serial | `cmd_received` |
| 6. WoL ушёл | `home/pc/status` + Serial | `wol_sent` |
| 7. ПК включился | глазами / пинг | host up |

### Коды `mqtt.state()` (PubSubClient)

| state | смысл |
|---|---|
| -4 | timeout |
| -3 | lost |
| -2 | failed connect (сеть/хост/порт/TLS) |
| -1 | disconnected |
| 1 | bad protocol |
| 2 | bad client id |
| 3 | unavailable |
| 4 | bad user/pass |
| 5 | unauthorized |

### Быстрые команды отладки

```powershell
# webhook → MQTT (конкретный ПК)
curl "https://YOUR.workers.dev/wol?token=SECRET&pc=pc2"

# статус ESP
curl http://esp32-wol.local/status

# WoL минуя облако
curl http://esp32-wol.local/wol?pc=pc1
```

---

## 7. Безопасность

- Не светите `WEBHOOK_TOKEN` и `secrets.env` / `config.h` в публичных репозиториях (см. `.gitignore`).
- Разные пароли MQTT для ESP и Worker.
- После отладки в настройках ESP снимите MQTT insecure и при необходимости добавьте CA.
- Страница `/config` без пароля — только в доверенной LAN (как вы и хотели).

---

## Структура

```text
esp32-wol-mqtt/
  wol_mqtt/
    wol_mqtt.ino
    config.h.example   ← дефолты / шаблон
  cloudflare-worker/
    worker.js
    wrangler.toml
    secrets.env.example
  tools/
    set-worker-secrets.ps1
  README.md
```
