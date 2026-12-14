const failedAuth = new Map();
const AUTH_WINDOW_MS = 10 * 60 * 1000;
const AUTH_FAILURE_LIMIT = 8;

function jsonResponse(body, status = 200) {
  return new Response(JSON.stringify(body), {
    status,
    headers: {
      "Content-Type": "application/json; charset=utf-8",
      "Cache-Control": "no-store",
      "X-Content-Type-Options": "nosniff",
    },
  });
}

function constantTimeEqual(left, right) {
  if (typeof left !== "string" || typeof right !== "string" ||
      left.length !== right.length) {
    return false;
  }
  let mismatch = 0;
  for (let i = 0; i < left.length; i += 1) {
    mismatch |= left.charCodeAt(i) ^ right.charCodeAt(i);
  }
  return mismatch === 0;
}

function authFailureResponse(request) {
  const ip = request.headers.get("CF-Connecting-IP") || "unknown";
  const now = Date.now();
  let record = failedAuth.get(ip);
  if (!record || now - record.startedAt > AUTH_WINDOW_MS) {
    record = { startedAt: now, count: 0 };
  }
  record.count += 1;
  failedAuth.set(ip, record);
  if (failedAuth.size > 1000) {
    for (const [key, value] of failedAuth) {
      if (now - value.startedAt > AUTH_WINDOW_MS) failedAuth.delete(key);
    }
  }
  return jsonResponse(
    { error: "PIN or device ID is incorrect." },
    record.count > AUTH_FAILURE_LIMIT ? 429 : 401,
  );
}

function authorized(request, env) {
  const configured = env.DEVICE_ID && env.DASHBOARD_PIN && env.BLYNK_AUTH_TOKEN;
  if (!configured) {
    return jsonResponse({ error: "Cloud relay is not configured." }, 503);
  }

  const deviceId = request.headers.get("X-Device-ID") || "";
  const pin = request.headers.get("X-Device-PIN") || "";
  if (!constantTimeEqual(deviceId, env.DEVICE_ID) ||
      !constantTimeEqual(pin, env.DASHBOARD_PIN)) {
    return authFailureResponse(request);
  }
  failedAuth.delete(request.headers.get("CF-Connecting-IP") || "unknown");
  return null;
}

async function blynkRequest(env, endpoint, query) {
  const url = new URL(`/external/api/${endpoint}`, env.BLYNK_API_BASE || "https://blynk.cloud");
  url.searchParams.set("token", env.BLYNK_AUTH_TOKEN);
  for (const [key, value] of Object.entries(query || {})) {
    url.searchParams.set(key, String(value));
  }
  const response = await fetch(url.toString(), { method: "GET" });
  if (!response.ok) throw new Error("Blynk API request failed");
  return response.text();
}

function numberValue(value, fallback = null) {
  if (value === undefined || value === null || value === "") return fallback;
  const number = Number(Array.isArray(value) ? value[0] : value);
  return Number.isFinite(number) ? number : fallback;
}

function boolValue(value) {
  return value === true || value === 1 || value === "1" || value === "true";
}

async function getStatus(env) {
  try {
    const [valuesText, onlineText] = await Promise.all([
      blynkRequest(env, "getAll"),
      blynkRequest(env, "isHardwareConnected"),
    ]);
    const values = JSON.parse(valuesText);
    if (!values || typeof values !== "object" || values.error) {
      throw new Error("Invalid Blynk datastream response");
    }
    const pin = (index) => values[`v${index}`] ?? values[`V${index}`];
    const connected = onlineText.trim() === "true";
    return jsonResponse({
      online: connected,
      time: pin(0) ?? "--:--:--",
      temperature: numberValue(pin(1)),
      humidity: numberValue(pin(2)),
      hourlyEnabled: boolValue(pin(3)),
      alarmEnabled: boolValue(pin(4)),
      alarmHour: numberValue(pin(5), 7),
      alarmMinute: numberValue(pin(6), 0),
      alarmMode: numberValue(pin(7), 0) === 1 ? "once" : "daily",
      displayMode: numberValue(pin(9), 2),
      subwayDirection: numberValue(pin(10), 0),
      updatedAt: new Date().toISOString(),
    });
  } catch {
    console.error("[Dashboard] Blynk status request failed.");
    return jsonResponse({ error: "Could not read device status from Blynk." }, 502);
  }
}

async function updateDatastreams(env, values) {
  try {
    await blynkRequest(env, "batch/update", values);
    return jsonResponse({ ok: true });
  } catch {
    console.error("[Dashboard] Blynk control request failed.");
    return jsonResponse({ error: "Could not send the command to the device." }, 502);
  }
}

async function handleControl(request, env) {
  const contentLength = Number(request.headers.get("Content-Length") || 0);
  if (contentLength > 2048) return jsonResponse({ error: "Request is too large." }, 413);

  let body;
  try {
    body = await request.json();
  } catch {
    return jsonResponse({ error: "Expected a JSON request body." }, 400);
  }

  if (!body || typeof body !== "object" || typeof body.action !== "string") {
    return jsonResponse({ error: "Invalid command." }, 400);
  }

  switch (body.action) {
    case "buzzer":
      return updateDatastreams(env, { V8: 1 });
    case "hourly":
      if (typeof body.enabled !== "boolean") {
        return jsonResponse({ error: "Invalid hourly alert value." }, 400);
      }
      return updateDatastreams(env, { V3: Number(body.enabled) });
    case "display-mode":
      if (!Number.isInteger(body.value) || body.value < 0 || body.value > 2) {
        return jsonResponse({ error: "Display mode must be 0, 1, or 2." }, 400);
      }
      return updateDatastreams(env, { V9: body.value });
    case "subway-direction":
      if (!Number.isInteger(body.value) || body.value < 0 || body.value > 1) {
        return jsonResponse({ error: "Subway direction must be 0 or 1." }, 400);
      }
      return updateDatastreams(env, { V10: body.value });
    case "alarm": {
      if (typeof body.enabled !== "boolean" ||
          typeof body.time !== "string" ||
          !/^\d{2}:\d{2}$/.test(body.time) ||
          (body.repeat !== "daily" && body.repeat !== "once")) {
        return jsonResponse({ error: "Invalid alarm settings." }, 400);
      }
      const [hour, minute] = body.time.split(":").map(Number);
      if (hour > 23 || minute > 59) {
        return jsonResponse({ error: "Alarm time is out of range." }, 400);
      }
      return updateDatastreams(env, {
        V4: Number(body.enabled),
        V5: hour,
        V6: minute,
        V7: body.repeat === "once" ? 1 : 0,
      });
    }
    default:
      return jsonResponse({ error: "Unsupported command." }, 400);
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/api/status" || url.pathname === "/api/control") {
      const authError = authorized(request, env);
      if (authError) return authError;
      if (url.pathname === "/api/status" && request.method === "GET") {
        return getStatus(env);
      }
      if (url.pathname === "/api/control" && request.method === "POST") {
        return handleControl(request, env);
      }
      return jsonResponse({ error: "Method not allowed." }, 405);
    }
    return env.ASSETS.fetch(request);
  },
};
