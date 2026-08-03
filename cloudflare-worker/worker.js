/**
 * Cloudflare Worker: webhook Алисы / curl → MQTT publish (HiveMQ WSS)
 *
 * Secrets:
 *   WEBHOOK_TOKEN, MQTT_HOST, MQTT_USER, MQTT_PASSWORD,
 *   MQTT_TOPIC?, MQTT_ONLINE_TOPIC?, MQTT_ACK_TOPIC?, MQTT_STATUS_TOPIC?
 *
 * Два навыка:
 *   .../wol?token=SECRET&pc=pc2  → «Включить компьютер»
 *   .../wol?token=SECRET&pc=pc1  → «Включить второй компьютер»
 *
 * «Включаю…» только после ack от ESP.
 * Иначе — быстрый ответ Алисе + до 3 фоновых попыток:
 *   ждём online (до ~2 мин) → сразу publish → короткий ack; при успехе стоп.
 */

const DEFAULT_TOPIC = "home/pc/cmd";
const DEFAULT_ONLINE_TOPIC = "home/pc/esp/online";
const DEFAULT_ACK_TOPIC = "home/pc/ack";
const DEFAULT_STATUS_TOPIC = "home/pc/status";
const PENDING_TOPIC = "home/pc/wake_pending";

const RETRY_COUNT = 3;
/** Макс. ждать появления ESP online перед publish */
const WAIT_ONLINE_MS = 2 * 60 * 1000;
/** После online — сколько ждать ack */
const ACK_AFTER_ONLINE_MS = 8 * 1000;
/** Короткое ожидание online в HTTP waitUntil (лимит CF) */
const FOREGROUND_BG_WAIT_MS = 20 * 1000;

const ACK_WAIT_MS = 1200;
const PRESENCE_WAIT_MS = 700;

const PC_META = {
  pc1: { id: "pc1", title: "второй компьютер" },
  pc2: { id: "pc2", title: "компьютер" },
};

function resolvePc({ urlPc, urlPayload, aliceCommand }) {
  if (urlPc && PC_META[urlPc]) return PC_META[urlPc];
  if (urlPc) return { id: urlPc, title: urlPc };

  const raw = `${urlPayload || ""} ${aliceCommand || ""}`.toLowerCase();

  if (
    raw.includes("pc1") ||
    raw.includes("втор") ||
    raw.includes("34:5a") ||
    raw.includes("основн")
  ) {
    return PC_META.pc1;
  }
  if (
    raw.includes("pc2") ||
    raw.includes("ноут") ||
    raw.includes("74:56") ||
    raw.includes("компьютер")
  ) {
    return PC_META.pc2;
  }
  if (urlPayload && PC_META[urlPayload]) return PC_META[urlPayload];
  if (urlPayload) return { id: urlPayload, title: urlPayload };

  return PC_META.pc2;
}

function mqttEnv(env) {
  return {
    host: env.MQTT_HOST,
    username: env.MQTT_USER,
    password: env.MQTT_PASSWORD,
    topic: env.MQTT_TOPIC || DEFAULT_TOPIC,
    onlineTopic: env.MQTT_ONLINE_TOPIC || DEFAULT_ONLINE_TOPIC,
    ackTopic: env.MQTT_ACK_TOPIC || DEFAULT_ACK_TOPIC,
    statusTopic: env.MQTT_STATUS_TOPIC || DEFAULT_STATUS_TOPIC,
  };
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    const stages = [];
    const push = (stage, detail, ok = true) => {
      stages.push({ stage, detail, ok, ts: new Date().toISOString() });
    };
    let alice = { isAlice: false, isPing: false, command: "" };

    try {
      push("webhook_hit", `${request.method} ${url.pathname}`);

      if (url.pathname !== "/wol" && url.pathname !== "/") {
        push("reject", "unknown path", false);
        return json({ ok: false, stages }, 404);
      }

      const token =
        url.searchParams.get("token") ||
        request.headers.get("X-Webhook-Token") ||
        "";

      if (!env.WEBHOOK_TOKEN || token !== env.WEBHOOK_TOKEN) {
        push("auth", "invalid or missing token", false);
        if (await looksLikeAlice(request)) {
          return aliceResponse(
            "Ошибка авторизации вебхука. Проверьте token в URL навыка.",
            stages,
            false
          );
        }
        return json({ ok: false, error: "unauthorized", stages }, 401);
      }
      push("auth", "token ok");

      alice = await parseAlice(request);
      const urlPc = url.searchParams.get("pc");

      if (alice.isAlice) {
        push("alice_request", alice.command || "(empty)");
        if (alice.isPing) {
          push("alice_ping", "ok");
          return aliceResponse("Webhook жив.", stages, true);
        }

        if (!alice.command && !urlPc) {
          push("alice_greeting", "no command and no pc=");
          return aliceResponse(
            "Навык запущен. Укажите pc в URL навыка или скажите: включи компьютер.",
            stages,
            true,
            false
          );
        }
      }

      if (!env.MQTT_HOST || !env.MQTT_USER || !env.MQTT_PASSWORD) {
        push("config", "MQTT secrets missing", false);
        if (alice.isAlice) {
          return aliceResponse("Сервер навыка настроен не полностью.", stages, false);
        }
        return json({ ok: false, error: "server misconfigured", stages }, 500);
      }

      const m = mqttEnv(env);
      const pc = resolvePc({
        urlPc,
        urlPayload: url.searchParams.get("payload"),
        aliceCommand: alice.command,
      });
      const payload = pc.id;
      push("pc_resolved", `${pc.id} (${pc.title})`);

      push("mqtt_deliver", `cmd=${payload}`);
      const result = await mqttDeliverWithAck({
        ...m,
        payload,
        ackWaitMs: ACK_WAIT_MS,
        presenceWaitMs: PRESENCE_WAIT_MS,
        foregroundAttempts: 1,
        onStage: push,
      });

      if (result.acked) {
        await clearPendingWake(m).catch(() => {});
        if (alice.isAlice) {
          return aliceResponse(`Включаю ${pc.title}.`, stages, true);
        }
        return json({ ok: true, pc: pc.id, acked: true, stages });
      }

      // Ставим «задачу» на cron + коротко пробуем в waitUntil
      push("ack_missing", `presence=${result.presence}; schedule retries`, false);
      const pending = {
        pc: payload,
        left: RETRY_COUNT,
        deadline: Date.now() + RETRY_COUNT * WAIT_ONLINE_MS,
      };
      const bg = (async () => {
        await setPendingWake(m, pending);
        const early = await mqttWaitOnlineThenCmd({
          ...m,
          payload,
          waitOnlineMs: FOREGROUND_BG_WAIT_MS,
          ackWaitMs: ACK_AFTER_ONLINE_MS,
        });
        if (early.acked) {
          await clearPendingWake(m);
          console.log("bg early ack ok", payload);
        }
      })();

      if (ctx && typeof ctx.waitUntil === "function") {
        ctx.waitUntil(bg.catch((err) => console.error("bg retry failed", err)));
      } else if (!alice.isAlice) {
        await bg;
      }

      if (alice.isAlice) {
        if (result.presence === "offline") {
          return aliceResponse(
            `Плата ESP сейчас офлайн. Как только она снова online — сразу отправлю команду (до 3 попыток, жду online до 2 минут каждая).`,
            stages,
            true
          );
        }
        return aliceResponse(
          `Не получила подтверждение от платы. Буду ждать online и сразу повторять команду (до 3 раз).`,
          stages,
          true
        );
      }

      return json({
        ok: false,
        pc: pc.id,
        acked: false,
        presence: result.presence,
        pending,
        stages,
      }, 504);
    } catch (err) {
      push("error", String(err && err.message ? err.message : err), false);
      if (alice?.isAlice || request.headers.get("content-type")?.includes("application/json")) {
        return aliceResponse(
          "Сбой связи с сервером навыка. Попробуйте ещё раз через несколько секунд.",
          stages,
          false
        );
      }
      return json({ ok: false, stages }, 502);
    }
  },

  /** Раз в минуту: pending → ждать online → сразу cmd → ack */
  async scheduled(_event, env, ctx) {
    if (!env.MQTT_HOST || !env.MQTT_USER || !env.MQTT_PASSWORD) return;
    const m = mqttEnv(env);
    ctx.waitUntil(
      processPendingWake(m).catch((err) => console.error("cron wake failed", err))
    );
  },
};

async function processPendingWake(m) {
  const pending = await readPendingWake(m);
  if (!pending || !pending.pc) {
    console.log("cron: no pending wake");
    return;
  }
  if (Date.now() > pending.deadline || pending.left <= 0) {
    console.log("cron: pending expired", pending);
    await clearPendingWake(m);
    return;
  }
  if (pending.busyUntil && Date.now() < pending.busyUntil) {
    console.log("cron: skip, busy until", pending.busyUntil);
    return;
  }

  pending.busyUntil = Date.now() + WAIT_ONLINE_MS + ACK_AFTER_ONLINE_MS + 15000;
  await setPendingWake(m, pending);

  console.log("cron: wait online then cmd", pending);
  const result = await mqttWaitOnlineThenCmd({
    ...m,
    payload: pending.pc,
    waitOnlineMs: WAIT_ONLINE_MS,
    ackWaitMs: ACK_AFTER_ONLINE_MS,
  });

  if (result.acked) {
    console.log("cron: ack received, clear pending");
    await clearPendingWake(m);
    return;
  }

  const next = {
    pc: pending.pc,
    left: pending.left - 1,
    deadline: pending.deadline,
  };
  if (next.left <= 0 || Date.now() > next.deadline) {
    console.log("cron: give up", next);
    await clearPendingWake(m);
    return;
  }
  await setPendingWake(m, next);
  console.log("cron: no ack after online wait, left=", next.left);
}

async function setPendingWake(m, pending) {
  await withMqttSession(m, async (ws) => {
    ws.send(buildPublishRetain(PENDING_TOPIC, JSON.stringify(pending)));
    await sleep(200);
  });
}

async function clearPendingWake(m) {
  await withMqttSession(m, async (ws) => {
    ws.send(buildPublishRetain(PENDING_TOPIC, ""));
    await sleep(200);
  });
}

async function readPendingWake(m) {
  try {
    return await withMqttSession(m, async (ws) => {
      ws.send(buildSubscribe(1, PENDING_TOPIC, 0));
      const deadline = Date.now() + 2000;
      while (Date.now() < deadline) {
        const msgs = await readMqttMessages(ws, Math.min(300, deadline - Date.now()));
        for (const msg of msgs) {
          if (msg.kind === "publish" && msg.topic === PENDING_TOPIC) {
            const raw = String(msg.payload || "").trim();
            if (!raw) return null;
            try {
              return JSON.parse(raw);
            } catch {
              return null;
            }
          }
        }
      }
      return null;
    });
  } catch (err) {
    console.error("readPendingWake", err);
    return null;
  }
}

/**
 * Ждём ESP online (до waitOnlineMs) → сразу publish → ждём ack.
 * Retained online при подписке тоже считается — publish сразу.
 */
async function mqttWaitOnlineThenCmd({
  host,
  username,
  password,
  topic,
  payload,
  onlineTopic,
  ackTopic,
  statusTopic,
  waitOnlineMs,
  ackWaitMs,
}) {
  try {
    return await withMqttSession({ host, username, password }, async (ws) => {
      let packetId = 1;
      ws.send(buildSubscribe(packetId++, onlineTopic, 0));
      ws.send(buildSubscribe(packetId++, ackTopic, 0));
      ws.send(buildSubscribe(packetId++, statusTopic, 0));

      let online = false;
      const onlineDeadline = Date.now() + waitOnlineMs;
      while (!online && Date.now() < onlineDeadline) {
        const msgs = await readMqttMessages(ws, Math.min(400, onlineDeadline - Date.now()));
        for (const msg of msgs) {
          if (msg.kind !== "publish" || msg.topic !== onlineTopic) continue;
          const val = String(msg.payload).trim().toLowerCase();
          if (val === "online") {
            online = true;
            console.log("esp online — publish immediately", payload);
            break;
          }
        }
      }

      if (!online) {
        console.log("esp still offline after wait", waitOnlineMs);
        return { acked: false, online: false };
      }

      const publishOnce = () => {
        const id = packetId++;
        ws.send(buildPublishQos1(topic, payload, id));
        return id;
      };

      publishOnce();
      const ackDeadline = Date.now() + ackWaitMs;
      while (Date.now() < ackDeadline) {
        const msgs = await readMqttMessages(ws, Math.min(300, ackDeadline - Date.now()));
        for (const msg of msgs) {
          if (msg.kind === "publish" && isEspAck(msg, payload, ackTopic, statusTopic)) {
            return { acked: true, online: true };
          }
        }
      }

      // Второй быстрый выстрел, если online есть, а ack не пришёл
      publishOnce();
      const ackDeadline2 = Date.now() + ackWaitMs;
      while (Date.now() < ackDeadline2) {
        const msgs = await readMqttMessages(ws, Math.min(300, ackDeadline2 - Date.now()));
        for (const msg of msgs) {
          if (msg.kind === "publish" && isEspAck(msg, payload, ackTopic, statusTopic)) {
            return { acked: true, online: true };
          }
        }
      }

      return { acked: false, online: true };
    });
  } catch (err) {
    console.error("mqttWaitOnlineThenCmd", err);
    return { acked: false, online: false };
  }
}

async function looksLikeAlice(request) {
  if (request.method !== "POST") return false;
  const ct = request.headers.get("content-type") || "";
  return ct.includes("application/json");
}

async function parseAlice(request) {
  const empty = { isAlice: false, isPing: false, command: "" };
  if (request.method !== "POST") return empty;
  const ct = request.headers.get("content-type") || "";
  if (!ct.includes("application/json")) return empty;

  let body;
  try {
    body = await request.clone().json();
  } catch {
    return empty;
  }

  if (!body || typeof body !== "object") return empty;
  if (!body.request && !body.session) return empty;

  const command =
    (body.request && (body.request.command || body.request.original_utterance)) ||
    "";
  const pingFlag = body.request && body.request.type === "Ping";

  return {
    isAlice: true,
    isPing: Boolean(pingFlag),
    command: String(command).trim(),
  };
}

function aliceResponse(text, stages, ok, endSession = true) {
  return json(
    {
      version: "1.0",
      response: {
        text,
        end_session: endSession,
      },
      session_state: { ok, stages },
    },
    200
  );
}

function json(body, status = 200) {
  return new Response(JSON.stringify(body, null, 2), {
    status,
    headers: { "content-type": "application/json; charset=utf-8" },
  });
}

async function withMqttSession({ host, username, password }, fn) {
  const url = `wss://${host}:8884/mqtt`;
  const clientId = `cfw-${crypto.randomUUID().slice(0, 8)}`;
  const ws = new WebSocket(url, ["mqtt"]);
  await waitOpen(ws, 10000);

  try {
    ws.send(buildConnect(clientId, username, password));
    const connack = await waitBinary(ws, 10000);
    if (!connack || connack[0] !== 0x20 || connack[3] !== 0x00) {
      throw new Error(`MQTT CONNACK failed: ${connack && dump(connack)}`);
    }
    return await fn(ws);
  } finally {
    try {
      ws.close();
    } catch (_) {}
  }
}

async function mqttDeliverWithAck({
  host,
  username,
  password,
  topic,
  payload,
  onlineTopic,
  ackTopic,
  statusTopic,
  ackWaitMs,
  presenceWaitMs = 700,
  foregroundAttempts,
  onStage,
}) {
  try {
    return await withMqttSession({ host, username, password }, async (ws) => {
      let packetId = 1;
      ws.send(buildSubscribe(packetId++, onlineTopic, 0));
      ws.send(buildSubscribe(packetId++, ackTopic, 0));
      ws.send(buildSubscribe(packetId++, statusTopic, 0));

      let presence = "unknown";
      const presenceDeadline = Date.now() + presenceWaitMs;
      while (Date.now() < presenceDeadline && presence === "unknown") {
        const msgs = await readMqttMessages(ws, Math.min(250, presenceDeadline - Date.now()));
        for (const m of msgs) {
          if (m.kind === "suback" && m.denied) {
            onStage?.(
              "esp_online_check",
              "subscribe denied — нужен subscribe у webhook-пользователя",
              false
            );
            presence = "unknown";
            break;
          }
          if (m.kind === "publish" && m.topic === onlineTopic) {
            const val = String(m.payload).trim().toLowerCase();
            if (val === "online") presence = "online";
            else if (val === "offline") presence = "offline";
            else presence = "unknown";
          }
        }
      }
      onStage?.("esp_online_check", presence, presence !== "offline");

      if (presence === "offline") {
        const pubId = packetId++;
        ws.send(buildPublishQos1(topic, payload, pubId));
        onStage?.("mqtt_published", `topic=${topic} payload=${payload} (esp offline)`);
        await sleep(150);
        return { acked: false, presence };
      }

      for (let attempt = 1; attempt <= foregroundAttempts; attempt++) {
        const pubId = packetId++;
        ws.send(buildPublishQos1(topic, payload, pubId));
        onStage?.("mqtt_published", `topic=${topic} payload=${payload} attempt=${attempt}`);

        const deadline = Date.now() + ackWaitMs;
        while (Date.now() < deadline) {
          const msgs = await readMqttMessages(ws, Math.min(200, deadline - Date.now()));
          for (const m of msgs) {
            if (m.kind === "publish" && isEspAck(m, payload, ackTopic, statusTopic)) {
              onStage?.("esp_ack", `${m.topic}: ${String(m.payload).slice(0, 80)}`);
              return { acked: true, presence };
            }
          }
        }
        onStage?.("esp_ack_timeout", `attempt=${attempt}`, false);
      }

      return { acked: false, presence };
    });
  } catch (err) {
    onStage?.("mqtt_deliver_error", String(err && err.message ? err.message : err), false);
    return { acked: false, presence: "unknown" };
  }
}

function isEspAck(m, pcId, ackTopic, statusTopic) {
  if (m.topic === ackTopic) {
    return String(m.payload).trim() === pcId;
  }
  if (m.topic === statusTopic) {
    const s = String(m.payload);
    if (!s.includes(`"last_cmd":"${pcId}"`) && !s.includes(`"last_target":"${pcId}"`)) {
      return false;
    }
    return (
      s.includes('"stage":"cmd_received"') ||
      s.includes('"stage":"wol_sending"') ||
      s.includes('"stage":"wol_sent"')
    );
  }
  return false;
}

async function readMqttMessages(ws, timeoutMs) {
  if (timeoutMs <= 0) return [];
  let frame;
  try {
    frame = await waitBinary(ws, timeoutMs);
  } catch {
    return [];
  }
  if (!frame || !frame.length) return [];

  const out = [];
  for (const pkt of splitMqttPackets(frame)) {
    const type = pkt[0] & 0xf0;
    if (type === 0x90) {
      out.push({ kind: "suback", denied: readSubackReturnCode(pkt) === 0x80 });
    } else if (type === 0x40) {
      const { next } = decodeRemainingLength(pkt, 1);
      const id = (pkt[next] << 8) | pkt[next + 1];
      out.push({ kind: "puback", packetId: id });
    } else if (type === 0x30) {
      // 0x30..0x3F — PUBLISH (любой QoS/RETAIN)
      const parsed = parsePublish(pkt);
      if (parsed) out.push({ kind: "publish", topic: parsed.topic, payload: parsed.payload });
    }
  }
  return out;
}

function waitOpen(ws, timeoutMs) {
  return new Promise((resolve, reject) => {
    const t = setTimeout(() => reject(new Error("WS open timeout")), timeoutMs);
    ws.addEventListener("open", () => {
      clearTimeout(t);
      resolve();
    });
    ws.addEventListener("error", () => {
      clearTimeout(t);
      reject(new Error("WS error on open"));
    });
  });
}

function waitBinary(ws, timeoutMs) {
  return new Promise((resolve, reject) => {
    const t = setTimeout(() => reject(new Error("WS message timeout")), timeoutMs);
    ws.addEventListener(
      "message",
      (ev) => {
        clearTimeout(t);
        const data = ev.data;
        if (data instanceof ArrayBuffer) {
          resolve(new Uint8Array(data));
          return;
        }
        if (ArrayBuffer.isView(data)) {
          resolve(new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
          return;
        }
        Promise.resolve(data)
          .then(async (d) => {
            if (typeof d === "string") {
              reject(new Error("WS text frame instead of binary"));
              return;
            }
            if (d && typeof d.arrayBuffer === "function") {
              resolve(new Uint8Array(await d.arrayBuffer()));
              return;
            }
            reject(new Error("unexpected WS payload type"));
          })
          .catch(reject);
      },
      { once: true }
    );
  });
}

function buildConnect(clientId, username, password) {
  const proto = encStr("MQTT");
  const vh = [
    ...proto,
    0x04,
    0xc2,
    0x00,
    0x3c,
    ...encStr(clientId),
    ...encStr(username),
    ...encStr(password),
  ];
  return new Uint8Array([0x10, ...encLen(vh.length), ...vh]);
}

function buildPublishQos1(topic, payload, packetId) {
  const topicBin = encStr(topic);
  const pay = te().encode(payload);
  const vh = [...topicBin, (packetId >> 8) & 0xff, packetId & 0xff, ...pay];
  return new Uint8Array([0x32, ...encLen(vh.length), ...vh]);
}

/** QoS0 + RETAIN */
function buildPublishRetain(topic, payload) {
  const topicBin = encStr(topic);
  const pay = te().encode(payload);
  const vh = [...topicBin, ...pay];
  return new Uint8Array([0x31, ...encLen(vh.length), ...vh]);
}

function buildSubscribe(packetId, topic, qos) {
  const topicBin = encStr(topic);
  const vh = [(packetId >> 8) & 0xff, packetId & 0xff, ...topicBin, qos & 0x03];
  return new Uint8Array([0x82, ...encLen(vh.length), ...vh]);
}

function decodeRemainingLength(frame, start) {
  let multiplier = 1;
  let value = 0;
  let i = start;
  for (let n = 0; n < 4; n++) {
    if (i >= frame.length) throw new Error("bad remaining length");
    const dig = frame[i++];
    value += (dig & 0x7f) * multiplier;
    multiplier *= 128;
    if ((dig & 0x80) === 0) break;
  }
  return { remaining: value, next: i };
}

function splitMqttPackets(frame) {
  const out = [];
  let i = 0;
  while (i < frame.length) {
    const start = i;
    i += 1;
    let remaining;
    try {
      const rl = decodeRemainingLength(frame, i);
      remaining = rl.remaining;
      i = rl.next;
    } catch {
      break;
    }
    const end = i + remaining;
    if (end > frame.length) {
      out.push(frame.slice(start));
      break;
    }
    out.push(frame.slice(start, end));
    i = end;
  }
  return out;
}

function readSubackReturnCode(pkt) {
  try {
    const { next } = decodeRemainingLength(pkt, 1);
    return pkt[next + 2];
  } catch {
    return 0;
  }
}

function parsePublish(frame) {
  const qos = (frame[0] & 0x06) >> 1;
  const { remaining, next: j } = decodeRemainingLength(frame, 1);
  let k = j;
  const tLen = (frame[k] << 8) | frame[k + 1];
  k += 2;
  const topic = td().decode(frame.slice(k, k + tLen));
  k += tLen;
  if (qos > 0) k += 2;
  const payload = td().decode(frame.slice(k, j + remaining));
  return { topic, payload };
}

function encStr(s) {
  const b = te().encode(s);
  return [b.length >> 8, b.length & 0xff, ...b];
}

function encLen(len) {
  const out = [];
  let x = len;
  do {
    let dig = x % 128;
    x = Math.floor(x / 128);
    if (x > 0) dig |= 0x80;
    out.push(dig);
  } while (x > 0);
  return out;
}

function te() {
  return new TextEncoder();
}

function td() {
  return new TextDecoder();
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

function dump(u8) {
  return [...u8].map((b) => b.toString(16).padStart(2, "0")).join(" ");
}
