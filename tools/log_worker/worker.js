// Takes the sanitized crash reports and logs the mod uploads and puts them in
// the R2 bucket bound as LOGS. Write-only: nothing here reads the bucket back,
// and the sender's address is not stored.
//
//   POST /upload/crash   a crash report, plain or gzip, up to 1 MB
//   POST /upload/log     a session log, plain or gzip, up to 2 MB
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
function crashLine(head, version, key) {
  const pick = (pattern) => (head.match(pattern) || [])[1] || "?";
  const code = pick(/\bcode=(0x[0-9A-Fa-f]{8})\b/);
  const fault = pick(/^fault: 0x[0-9A-Fa-f]+\s+([A-Za-z0-9_.-]{1,40}\+0x[0-9A-Fa-f]{1,12})$/m);
  const access = pick(/^access=([a-z]{1,8} address=0x[0-9A-Fa-f]{1,16})$/m);
  return `Crash on ${version}: ${code} at ${fault} (${access})\n\`${key}\``;
}

export default {
  async fetch(request, env, ctx) {
    const match = new URL(request.url).pathname.match(/^\/upload\/(crash|log)$/);
    if (request.method !== "POST" || !match)
      return new Response("not found", { status: 404 });
    const kind = match[1];
    const { limit, looksRight } = KINDS[kind];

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

    if (kind === "crash" && env.DISCORD_WEBHOOK) {
      ctx.waitUntil(fetch(env.DISCORD_WEBHOOK, {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: JSON.stringify({
          content: crashLine(head, version, key),
          allowed_mentions: { parse: [] },
        }),
      }).catch(() => {}));
    }
    return new Response("ok");
  },
};
