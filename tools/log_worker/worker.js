// Takes the sanitized crash reports and logs the mod uploads and puts them in
// the R2 bucket bound as LOGS. The sender's address is not stored. One address
// gets a few uploads a minute (the UPLOADS rate limit in wrangler.toml).
//
//   POST /upload/crash   a crash report, plain or gzip, up to 1 MB
//   POST /upload/log     a session log, plain or gzip, up to 2 MB
//   GET  /view/<key>?sig=<signature>   one stored file as text
//
// Secrets (wrangler secret put): DISCORD_WEBHOOK posts a line per crash and,
// unless DISCORD_WEBHOOK_LOGS names another channel, per log. With LINK_KEY
// set, that line carries a signed /view link; whoever can read the channel
// can read the file. Without LINK_KEY nothing can be read back through here.
//
// Headers: x-timestone-version (the mod's version) and x-timestone-install
// (32 hex characters the mod made up on first run; not a Steam ID).

const KINDS = {
  crash: {
    limit: 1_000_000,
    looksRight: (head) => head.startsWith("=== UMVC3Hook crash"),
  },
  log: {
    limit: 2_000_000,
    looksRight: (head) =>
      head.startsWith("Environment: ") || head.includes("UMVC3Hook Log Start"),
  },
};

// The first few thousand characters of the file, unpacked if it is gzip.
async function readHead(bytes, gzipped) {
  if (!gzipped) return new TextDecoder().decode(bytes.slice(0, 4096));
  const reader = new Blob([bytes]).stream()
    .pipeThrough(new DecompressionStream("gzip")).getReader();
  const decoder = new TextDecoder();
  let text = "";
  try {
    while (text.length < 4096) {
      const { value, done } = await reader.read();
      if (done) break;
      text += decoder.decode(value, { stream: true });
    }
  } catch {
    return "";
  }
  reader.cancel().catch(() => {});
  return text;
}

// One line for Discord, built only from fields of a fixed shape, so an
// upload cannot put text of its own choosing in the channel.
function crashLine(head, version, where) {
  const pick = (pattern) => (head.match(pattern) || [])[1] || "?";
  const code = pick(/\bcode=(0x[0-9A-Fa-f]{8})\b/);
  const fault = pick(/^fault: 0x[0-9A-Fa-f]+\s+([A-Za-z0-9_.-]{1,40}\+0x[0-9A-Fa-f]{1,12})$/m);
  const access = pick(/^access=([a-z]{1,8} address=0x[0-9A-Fa-f]{1,16})$/m);
  return `Crash on ${version}: ${code} at ${fault} (${access})\n${where}`;
}

const KEY_SHAPE =
  /^(crash|log)\/[0-9.a-z]{1,16}\/\d{4}-\d{2}-\d{2}\/[0-9a-z-]{1,80}\.log(\.gz)?$/;

function hmacKey(secret) {
  return crypto.subtle.importKey("raw", new TextEncoder().encode(secret),
    { name: "HMAC", hash: "SHA-256" }, false, ["sign", "verify"]);
}

// The signature for one file's key, as hex.
async function sign(secret, key) {
  const mac = await crypto.subtle.sign("HMAC", await hmacKey(secret),
    new TextEncoder().encode(key));
  return [...new Uint8Array(mac)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

// GET /view/<key>?sig=...: the file as text, unpacked if it is gzip. Anything
// wrong (no LINK_KEY, bad signature, no such file) is the same 404.
async function view(url, env) {
  const missing = new Response("not found", { status: 404 });
  const key = decodeURIComponent(url.pathname.slice("/view/".length));
  const sig = url.searchParams.get("sig") || "";
  if (!env.LINK_KEY || !KEY_SHAPE.test(key) || !/^[0-9a-f]{64}$/.test(sig))
    return missing;
  const mac = Uint8Array.from(sig.match(/../g), (pair) => parseInt(pair, 16));
  const valid = await crypto.subtle.verify("HMAC", await hmacKey(env.LINK_KEY),
    mac, new TextEncoder().encode(key));
  if (!valid) return missing;
  const object = await env.LOGS.get(key);
  if (!object) return missing;
  const body = key.endsWith(".gz")
    ? object.body.pipeThrough(new DecompressionStream("gzip"))
    : object.body;
  return new Response(body, {
    headers: {
      "content-type": "text/plain; charset=utf-8",
      "cache-control": "private, no-store",
      "x-content-type-options": "nosniff",
      "x-robots-tag": "noindex",
    },
  });
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (request.method === "GET" && url.pathname.startsWith("/view/"))
      return view(url, env);
    const match = url.pathname.match(/^\/upload\/(crash|log)$/);
    if (request.method !== "POST" || !match)
      return new Response("not found", { status: 404 });
    const kind = match[1];
    const { limit, looksRight } = KINDS[kind];

    // The sender's address is the counting key only; it is not stored.
    if (env.UPLOADS) {
      const address = request.headers.get("cf-connecting-ip") || "unknown";
      const { success } = await env.UPLOADS.limit({ key: address });
      if (!success) return new Response("too many uploads", { status: 429 });
    }

    const declared = Number(request.headers.get("content-length"));
    if (!declared || declared > limit)
      return new Response("too large", { status: 413 });
    const bytes = new Uint8Array(await request.arrayBuffer());
    if (bytes.byteLength > limit)
      return new Response("too large", { status: 413 });

    const gzipped = bytes[0] === 0x1f && bytes[1] === 0x8b;
    const head = await readHead(bytes, gzipped);
    if (!looksRight(head))
      return new Response("not a Timestone file", { status: 400 });

    const version =
      (request.headers.get("x-timestone-version") || "")
        .replace(/[^0-9.]/g, "").slice(0, 16) || "unknown";
    const sent = request.headers.get("x-timestone-install") || "";
    const install = /^[0-9a-f]{32}$/.test(sent) ? sent : "anonymous";
    const day = new Date().toISOString().slice(0, 10);
    const key = `${kind}/${version}/${day}/${install}-${crypto.randomUUID()}` +
      (gzipped ? ".log.gz" : ".log");

    await env.LOGS.put(key, bytes, {
      httpMetadata: { contentType: gzipped ? "application/gzip" : "text/plain" },
    });

    // A line in Discord for each upload. Logs go to DISCORD_WEBHOOK_LOGS when
    // that is set (they are many more than crashes), else to the same channel.
    const webhook = kind === "crash"
      ? env.DISCORD_WEBHOOK
      : env.DISCORD_WEBHOOK_LOGS || env.DISCORD_WEBHOOK;
    if (webhook) {
      const size = `${Math.max(1, Math.round(bytes.byteLength / 1024))} KB`;
      // <...> keeps Discord from fetching the link for a preview.
      const where = env.LINK_KEY
        ? `<${url.origin}/view/${key}?sig=${await sign(env.LINK_KEY, key)}>`
        : `\`${key}\``;
      const content = kind === "crash"
        ? crashLine(head, version, where)
        : `Log from ${version} (${size}, install ${install.slice(0, 8)})\n${where}`;
      ctx.waitUntil(fetch(webhook, {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: JSON.stringify({ content, allowed_mentions: { parse: [] } }),
      }).catch(() => {}));
    }
    return new Response("ok");
  },
};
