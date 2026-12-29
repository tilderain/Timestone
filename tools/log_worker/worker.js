// Takes the sanitized crash reports, logs and desync replays the mod uploads
// and puts them in the R2 bucket bound as LOGS. The sender's address is not stored. One address
// gets a few uploads a minute (the UPLOADS rate limit in wrangler.toml).
//
//   POST /upload/crash   a crash report, plain or gzip, up to 1 MB
//   POST /upload/log     a session log, plain or gzip, up to 2 MB
//   POST /upload/desync  the replay (.tsr) of a game that desynced, names
//                        blanked, plain or gzip, up to 300 KB
//   POST /upload/crashreplay  the replay (.tsr) of the netplay game a crash
//                        ended, names blanked, plain or gzip, up to 300 KB.
//                        Kept under crash/ beside the crash report (the same
//                        install ID begins both names) and paused with crash
//   GET  /upload/<kind>  whether that kind is being taken: "ok", or 503 "paused"
//   GET  /view/<key>?sig=<signature>   one stored file, unpacked: a log as
//                                      text, a replay as a download
//   GET  /list?prefix=<prefix>         the stored keys, one a line (LIST_KEY)
//   POST /pause/<crash|log|desync>/<on|off>   pause or resume that kind (tools/log_worker/pause)
//   POST /wipe/<crash|log|desync>      delete the Discord lines of that kind's
//                                      channel, some at a time (tools/log_worker/wipe)
//
// Pausing: each kind is paused separately. A paused kind is
// answered 503 "paused" before its body is read, and the mod asks with the
// GET before it sends anything and stops there. The switch is the PAUSE_KEY
// secret sent as "authorization: Bearer <key>"; without that secret set there
// is no switch (tools/log_worker/pause makes and stores one on first use).
// It acts at once, and says so in Discord: in the channel that
// kind's uploads go to. What is paused is kept in the bucket as
// control/paused-<kind>, which nothing here serves.
//
// Wiping: Discord lets a webhook delete a message of its own only by the
// message's number, and it cannot read the channel to find one. So each line
// posted is posted with ?wait=true, which answers with the message, and its
// number is kept in the bucket as control/discord/<kind>/<number>. A wipe
// deletes those messages and then the numbers; lines posted before this was
// deployed have no number here and stay. It takes the same PAUSE_KEY as the
// pause switch. The files in the bucket are not touched.
//
// Secrets (wrangler secret put): DISCORD_WEBHOOK posts a line per crash.
// Crash replays, logs and desync replays get a line there too, unless
// DISCORD_WEBHOOK_LOGS or DISCORD_WEBHOOK_DESYNC names another channel for
// the last two. With LINK_KEY
// set, that line carries a signed /view link; whoever can read the channel
// can read the file. LIST_KEY is for tools/log_worker/synclogs: sent as
// "Authorization: Bearer <LIST_KEY>" it lists the bucket and opens /view
// without a signature. With neither secret set nothing can be read back.
//
// Headers: x-timestone-version (the mod's version) and x-timestone-install
// (32 hex characters the mod made up on first run; not a Steam ID). A desync
// replay also has x-timestone-match (16 hex characters, random per connection
// and the same from both players) and x-timestone-game (the game's number in
// that match): its name begins <match>-g<game>-, so the two players' files of
// one game list side by side. x-timestone-sent is "manual" (the player sent
// it by hand: the Esc menu's button, a yes to the crash dialog) or "auto"
// (AutoUploadLogs); the name ends -manual or -auto, and the Discord line says
// which. Versions before 0.6.108 send neither, and their names have no ending.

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
  desync: {
    limit: 300_000,
    extension: ".tsr",
    looksRight: (head) => head.startsWith("TSRP"),
  },
  // Stored and paused as part of "crash".
  crashreplay: {
    limit: 300_000,
    extension: ".tsr",
    folder: "crash",
    looksRight: (head) => head.startsWith("TSRP"),
  },
};

// The first few thousand bytes of the file, unpacked if it is gzip. Only that
// much is unpacked, whatever the file's size.
async function readHead(bytes, gzipped) {
  if (!gzipped) return bytes.slice(0, 4096);
  const reader = new Blob([bytes]).stream()
    .pipeThrough(new DecompressionStream("gzip")).getReader();
  const head = new Uint8Array(4096);
  let size = 0;
  try {
    while (size < head.length) {
      const { value, done } = await reader.read();
      if (done) break;
      const part = value.subarray(0, head.length - size);
      head.set(part, size);
      size += part.length;
    }
  } catch {
    return new Uint8Array(0);
  }
  reader.cancel().catch(() => {});
  return head.subarray(0, size);
}

// One line for Discord, built only from fields of a fixed shape, so an
// upload cannot put text of its own choosing in the channel.
function crashLine(head, version, where, how) {
  const pick = (pattern) => (head.match(pattern) || [])[1] || "?";
  const code = pick(/\bcode=(0x[0-9A-Fa-f]{8})\b/);
  const fault = pick(/^fault: 0x[0-9A-Fa-f]+\s+([A-Za-z0-9_.-]{1,40}\+0x[0-9A-Fa-f]{1,12})$/m);
  const access = pick(/^access=([a-z]{1,8} address=0x[0-9A-Fa-f]{1,16})$/m);
  return `Crash on ${version}${how && ", " + how}: ${code} at ${fault} (${access})\n${where}`;
}

// Character ids as the game numbers them (kCharNames in LaunchMenu.cpp).
const CHARACTERS = [
  "None", "Ryu", "Chun-Li", "Akuma", "Chris", "Wesker", "Viewtiful Joe", "Dante", "Trish",
  "Frank West", "Spencer", "Arthur", "Amaterasu", "Zero", "Tron", "Morrigan", "Hsien-Ko",
  "Felicia", "C. Viper", "Haggar", "Jill", "Strider", "Vergil", "Phoenix Wright", "Firebrand",
  "Nemesis", "Spider-Man", "Captain America", "Wolverine", "Magneto", "Hulk", "She-Hulk",
  "Taskmaster", "Iron Man", "Thor", "Dr. Doom", "Phoenix", "Shuma-Gorath", "MODOK", "Dormammu",
  "Deadpool", "Storm", "Super-Skrull", "Sentinel", "X-23", "Nova", "Rocket Raccoon",
  "Ghost Rider", "Iron Fist", "Dr. Strange", "Hawkeye", "Galactus",
];

// What a replay's header says, as a line for Discord: the two teams, the
// frame the desync was noticed on (or the one the crash was on) and which
// player sent the file. Read from fixed places in ReplayFileHeader (replay.h;
// little-endian, unpadded): desyncFrame at 64, crashFrame at 68, localSide at
// 84, config.chars[2][3] at 90. Numbers and names from the list above only.
// Empty when the header is not all there.
function replayLine(head, crash) {
  if (head.length < 114) return "";
  const view = new DataView(head.buffer, head.byteOffset, head.byteLength);
  const team = (index) => [0, 1, 2]
    .map((slot) => CHARACTERS[view.getInt32(90 + (index * 3 + slot) * 4, true)] || "?")
    .join("/");
  const frame = view.getInt32(crash ? 68 : 64, true);
  const side = view.getUint8(84);
  return `${team(0)} vs ${team(1)}, ${crash ? "crash" : "desync"} at frame ${frame >= 0 ? frame : "?"}` +
    (side < 2 ? `, sent by P${side + 1}` : "") + "\n";
}

const KEY_SHAPE =
  /^((crash|log)\/[0-9.a-z]{1,16}\/\d{4}-\d{2}-\d{2}\/[0-9a-z-]{1,80}\.log|(desync|crash)\/[0-9.a-z]{1,16}\/\d{4}-\d{2}-\d{2}\/[0-9a-z-]{1,120}\.tsr)(\.gz)?$/;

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

// Whether the request carries LIST_KEY. The two are compared as digests, so
// the time taken says nothing about how much of a guess was right.
async function hasListKey(request, env) {
  const sent = (request.headers.get("authorization") || "").match(/^Bearer (.+)$/);
  if (!env.LIST_KEY || !sent) return false;
  const digest = async (text) => new Uint8Array(
    await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text)));
  const [a, b] = await Promise.all([digest(sent[1]), digest(env.LIST_KEY)]);
  let differ = 0;
  for (let i = 0; i < a.length; ++i) differ |= a[i] ^ b[i];
  return differ === 0;
}

// GET /list?prefix=...&cursor=...: up to 1000 keys, one a line; when there
// are more, a last line "cursor=<value>" to ask for the next part with.
async function list(request, url, env) {
  const prefix = url.searchParams.get("prefix") || "";
  if (!(await hasListKey(request, env)) || !/^[0-9a-z./-]{0,120}$/.test(prefix))
    return new Response("not found", { status: 404 });
  const page = await env.LOGS.list({
    prefix, limit: 1000, cursor: url.searchParams.get("cursor") || undefined,
  });
  let text = page.objects.map((object) => object.key + "\n").join("");
  if (page.truncated) text += `cursor=${page.cursor}\n`;
  return new Response(text, {
    headers: { "content-type": "text/plain; charset=utf-8", "cache-control": "private, no-store" },
  });
}

// GET /view/<key>?sig=...: the file, unpacked if it is gzip: a log as text, a
// replay as a file to save. Anything
// wrong (bad signature and no LIST_KEY, no such file) is the same 404.
async function view(request, url, env) {
  const missing = new Response("not found", { status: 404 });
  const key = decodeURIComponent(url.pathname.slice("/view/".length));
  if (!KEY_SHAPE.test(key)) return missing;
  if (!(await hasListKey(request, env))) {
    const sig = url.searchParams.get("sig") || "";
    if (!env.LINK_KEY || !/^[0-9a-f]{64}$/.test(sig)) return missing;
    const mac = Uint8Array.from(sig.match(/../g), (pair) => parseInt(pair, 16));
    const valid = await crypto.subtle.verify("HMAC", await hmacKey(env.LINK_KEY),
      mac, new TextEncoder().encode(key));
    if (!valid) return missing;
  }
  const object = await env.LOGS.get(key);
  if (!object) return missing;
  // ?raw=1: the bytes as stored, still gzip, for synclogs to unpack itself.
  if (url.searchParams.get("raw") === "1")
    return new Response(object.body, {
      headers: { "content-type": "application/octet-stream", "cache-control": "private, no-store" },
    });
  const body = key.endsWith(".gz")
    ? object.body.pipeThrough(new DecompressionStream("gzip"))
    : object.body;
  const replay = /\.tsr(\.gz)?$/.test(key);
  return new Response(body, {
    headers: {
      "content-type": replay ? "application/octet-stream" : "text/plain; charset=utf-8",
      ...(replay && {
        "content-disposition":
          `attachment; filename="${key.split("/").pop().replace(/\.gz$/, "")}"`,
      }),
      "cache-control": "private, no-store",
      "x-content-type-options": "nosniff",
      "x-robots-tag": "noindex",
    },
  });
}

const pauseMarker = (kind) => `control/paused-${kind}`;
const webhookFor = (kind, env) =>
  (kind === "log" && env.DISCORD_WEBHOOK_LOGS) ||
  (kind === "desync" && env.DISCORD_WEBHOOK_DESYNC) ||
  env.DISCORD_WEBHOOK;
const KIND_NAMES = { crash: "Crash logs and crash replays", log: "Logs", desync: "Desync replays" };

// A line to the channel of that kind, and its message number kept for a wipe.
// True if Discord took it.
const postedMarker = (kind, id) => `control/discord/${kind}/${id}`;
async function post(env, kind, content) {
  const webhook = webhookFor(kind, env);
  if (!webhook) return false;
  try {
    const answer = await fetch(`${webhook}?wait=true`, {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ content, allowed_mentions: { parse: [] } }),
    });
    if (!answer.ok) return false;
    const { id } = await answer.json();
    if (/^\d{5,25}$/.test(id || "")) await env.LOGS.put(postedMarker(kind, id), "");
    return true;
  } catch {
    return false;
  }
}

async function hasPauseKey(request, env) {
  const given = (request.headers.get("authorization") || "").replace(/^Bearer /, "");
  return Boolean(env.PAUSE_KEY && given &&
    await sign(env.PAUSE_KEY, "pause") === await sign(given, "pause"));
}

// POST /wipe/<kind>: deletes up to WIPE_BATCH of that channel's lines and
// answers "deleted <n>, left <m>" (and "wait <seconds>" when Discord says to
// slow down); the caller asks again until none are left. A batch keeps one
// request within a worker's count of outgoing requests. A message Discord no
// longer has (404) counts as deleted.
const WIPE_BATCH = 40;
async function wipe(request, env, kind) {
  if (!(await hasPauseKey(request, env)))
    return new Response("not found", { status: 404 });
  const webhook = webhookFor(kind, env);
  if (!webhook) return new Response("no webhook for that kind\n", { status: 409 });
  const prefix = postedMarker(kind, "");
  const page = await env.LOGS.list({ prefix, limit: WIPE_BATCH });
  const done = [];
  let wait = 0;
  for (const { key } of page.objects) {
    const answer = await fetch(`${webhook}/messages/${key.slice(prefix.length)}`, { method: "DELETE" })
      .catch(() => null);
    if (answer && (answer.status === 204 || answer.status === 404)) { done.push(key); continue; }
    if (answer && answer.status === 429)
      wait = Math.ceil(Number((await answer.json().catch(() => ({}))).retry_after) || 1);
    else wait = 5; // Discord unreachable or refusing: they are left for the next try
    break;
  }
  if (done.length) await env.LOGS.delete(done);
  const left = page.objects.length - done.length;
  return new Response(`deleted ${done.length}, left ${left}${page.truncated ? "+" : ""}` +
    `${wait ? `, wait ${wait}` : ""}\n`);
}

// POST /pause/<kind>/<on|off>. A wrong or missing key is the same 404 as no
// such address.
async function pause(request, env, kind, on) {
  if (!(await hasPauseKey(request, env)))
    return new Response("not found", { status: 404 });
  if (on) await env.LOGS.put(pauseMarker(kind), new Date().toISOString());
  else await env.LOGS.delete(pauseMarker(kind));
  const content = `${KIND_NAMES[kind]} are ${on ? "paused" : "unpaused"}`;
  const told = await post(env, kind, content);
  return new Response(`${content}${told ? "" : " (Discord was not told)"}\n`);
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (request.method === "GET" && url.pathname.startsWith("/view/"))
      return view(request, url, env);
    if (request.method === "GET" && url.pathname === "/list")
      return list(request, url, env);
    const switched = url.pathname.match(/^\/pause\/(crash|log|desync)\/(on|off)$/);
    if (request.method === "POST" && switched)
      return pause(request, env, switched[1], switched[2] === "on");
    const wiped = url.pathname.match(/^\/wipe\/(crash|log|desync)$/);
    if (request.method === "POST" && wiped)
      return wipe(request, env, wiped[1]);
    const match = url.pathname.match(/^\/upload\/(crash|log|desync|crashreplay)$/);
    if (!match || (request.method !== "POST" && request.method !== "GET"))
      return new Response("not found", { status: 404 });
    const kind = match[1];
    const { limit, looksRight, extension = ".log", folder = kind } = KINDS[kind];
    // Before anything else, so a paused upload costs no read and no count.
    if (await env.LOGS.head(pauseMarker(folder)))
      return new Response("paused", { status: 503 });
    if (request.method === "GET")
      return new Response("ok", { headers: { "cache-control": "no-store" } });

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
    const headBytes = await readHead(bytes, gzipped);
    const head = new TextDecoder().decode(headBytes);
    if (!looksRight(head))
      return new Response("not a Timestone file", { status: 400 });

    const version =
      (request.headers.get("x-timestone-version") || "")
        .replace(/[^0-9.]/g, "").slice(0, 16) || "unknown";
    const sent = request.headers.get("x-timestone-install") || "";
    const install = /^[0-9a-f]{32}$/.test(sent) ? sent : "anonymous";
    const day = new Date().toISOString().slice(0, 10);
    const pairing = kind === "desync" &&
      /^[0-9a-f]{16}$/.test(request.headers.get("x-timestone-match") || "") &&
      /^\d{1,10}$/.test(request.headers.get("x-timestone-game") || "")
      ? `${request.headers.get("x-timestone-match")}-g${request.headers.get("x-timestone-game")}`
      : "";
    const how = { manual: "manual", auto: "auto" }[request.headers.get("x-timestone-sent")] || "";
    const key = `${folder}/${version}/${day}/${pairing && pairing + "-"}${install}-${crypto.randomUUID()}` +
      (how && "-" + how) + extension + (gzipped ? ".gz" : "");

    await env.LOGS.put(key, bytes, {
      httpMetadata: {
        contentType: gzipped ? "application/gzip"
          : extension === ".tsr" ? "application/octet-stream" : "text/plain",
      },
    });

    // A line in Discord for each upload. Logs and desync replays go to
    // DISCORD_WEBHOOK_LOGS and DISCORD_WEBHOOK_DESYNC when those are set, else
    // to the crashes' channel.
    const webhook = webhookFor(folder, env);
    if (webhook) {
      const size = `${Math.max(1, Math.round(bytes.byteLength / 1024))} KB`;
      // <...> keeps Discord from fetching the link for a preview.
      const where = env.LINK_KEY
        ? `<${url.origin}/view/${key}?sig=${await sign(env.LINK_KEY, key)}>`
        : `\`${key}\``;
      const content = kind === "crash"
        ? crashLine(head, version, where, how)
        : `${{ desync: "Desync replay", crashreplay: "Crash replay" }[kind] || "Log"} from ${version} ` +
          `(${size}, install ${install.slice(0, 8)}${how && ", " + how}${pairing && ", match " + pairing})\n` +
          `${extension === ".tsr" ? replayLine(headBytes, kind === "crashreplay") : ""}${where}`;
      ctx.waitUntil(post(env, folder, content));
    }
    return new Response("ok");
  },
};
