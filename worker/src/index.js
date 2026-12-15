// Pour Decisions payment service (Cloudflare Worker)
//
//   Square  --webhook-->  /square/webhook   payment completed -> credits added to the ledger
//   Machine --polls---->  /claim            takes any new credits (and zeroes them here)
//   Machine ----------->  /config           payment link + price text for the QR screen
//
// Secrets (set by the deploy workflow from GitHub secrets):
//   SQUARE_SIGNATURE_KEY  from the Square webhook subscription
//   MACHINE_TOKEN         a long passphrase also typed into the machine's WiFi setup page
//
// The machine proves it knows MACHINE_TOKEN with an HMAC over a fresh nonce and the time,
// and checks the same kind of HMAC on every answer, so nobody can fake or replay credits.

import { DurableObject } from "cloudflare:workers";

const enc = new TextEncoder();

async function hmacHex(key, msg) {
  const k = await crypto.subtle.importKey("raw", enc.encode(key), { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  const sig = await crypto.subtle.sign("HMAC", k, enc.encode(msg));
  return [...new Uint8Array(sig)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

async function hmacBase64(key, msg) {
  const k = await crypto.subtle.importKey("raw", enc.encode(key), { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  const sig = await crypto.subtle.sign("HMAC", k, enc.encode(msg));
  return btoa(String.fromCharCode(...new Uint8Array(sig)));
}

function sameString(a, b) {
  if (typeof a !== "string" || typeof b !== "string" || a.length !== b.length) return false;
  let d = 0;
  for (let i = 0; i < a.length; i++) d |= a.charCodeAt(i) ^ b.charCodeAt(i);
  return d === 0;
}

function json(obj, status = 200) {
  return new Response(JSON.stringify(obj), { status, headers: { "content-type": "application/json" } });
}

function creditsFor(cents, env) {
  // Exact bundle prices always count. Whole multiples (a customer raising the quantity on
  // the link) count only when LOCATION_ID limits us to the machine's own Square location,
  // so other sales on the same account can't turn into free shots.
  let bundles = {};
  try { bundles = JSON.parse(env.BUNDLES || "{}"); } catch { /* bad config */ }
  if (bundles[String(cents)]) return Number(bundles[String(cents)]);
  if (!env.LOCATION_ID || cents <= 0) return 0;
  const prices = Object.keys(bundles).map(Number).filter((p) => p > 0).sort((x, y) => y - x);
  for (const p of prices) if (cents % p === 0) return (cents / p) * Number(bundles[String(p)]);
  return 0;
}

// Checks the machine's signed request. Returns the nonce, or null if it isn't genuine.
async function machineNonce(url, env, action) {
  const n = url.searchParams.get("n") || "";
  const t = Number(url.searchParams.get("t") || 0);
  const sig = url.searchParams.get("sig") || "";
  if (!env.MACHINE_TOKEN || !/^[0-9a-f]{16,64}$/.test(n)) return null;
  if (Math.abs(Date.now() / 1000 - t) > 300) return null;          // older than 5 minutes
  const want = await hmacHex(env.MACHINE_TOKEN, `${action}:${n}:${t}`);
  return sameString(sig, want) ? n : null;
}

export class Ledger extends DurableObject {
  // Adds credits for a payment once, however many times Square sends it.
  async add(paymentId, credits) {
    const key = "pay:" + paymentId;
    if (await this.ctx.storage.get(key)) return false;
    const pending = (await this.ctx.storage.get("pending")) || 0;
    await this.ctx.storage.put({ [key]: { credits, at: Date.now() }, pending: pending + credits });
    return true;
  }

  // Hands over all waiting credits. A nonce can only be used once.
  async claim(nonce) {
    const used = (await this.ctx.storage.get("nonces")) || [];
    if (used.includes(nonce)) return null;
    used.push(nonce);
    const pending = (await this.ctx.storage.get("pending")) || 0;
    await this.ctx.storage.put({ nonces: used.slice(-500), pending: 0 });
    return pending;
  }

  async peek() {
    return (await this.ctx.storage.get("pending")) || 0;
  }
}

function safeLink(u) {
  return /^https:\/\/[\w.-]+\/[\w\/?=&.%-]*$/.test(u || "") ? u : "";
}

// The page the machine's QR code opens: one button per Square payment link.
function buyPage(env) {
  const single = safeLink(env.LINK_SINGLE), bundle = safeLink(env.LINK_BUNDLE);
  const btn = (href, big, small) => href
    ? `<a class="b" href="${href}"><span>${big}</span><small>${small}</small></a>` : "";
  const html = `<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Pour Decisions</title>
<link href="https://fonts.googleapis.com/css2?family=Limelight&family=Josefin+Sans:wght@600&display=swap" rel="stylesheet">
<style>
body{margin:0;min-height:100vh;background:#0f1f1a;color:#e8d7a7;font-family:'Josefin Sans',sans-serif;
 display:flex;flex-direction:column;align-items:center;justify-content:center;padding:24px;box-sizing:border-box;text-align:center}
.f{border:2px solid #c9a248;outline:1px solid #5a5434;outline-offset:-8px;padding:32px 22px;max-width:380px;width:100%}
h1{font-family:Limelight,serif;font-weight:400;font-size:44px;letter-spacing:4px;margin:0}
h2{font-family:Limelight,serif;font-weight:400;color:#c9a248;letter-spacing:6px;margin:4px 0 22px}
.b{display:block;border:2px solid #c9a248;background:#17302a;color:#c9a248;text-decoration:none;padding:16px;margin:14px 0}
.b span{display:block;font-family:Limelight,serif;font-size:26px;letter-spacing:2px}
.b small{color:#e8d7a7;font-size:15px}
p{color:#9aa894;font-size:14px;margin-top:20px}
</style></head><body><div class="f">
<h1>POUR</h1><h2>DECISIONS</h2>
${btn(single, "1 SHOT", "$3")}${btn(bundle, "4 SHOTS", "$10 &middot; best value")}
${single || bundle ? "" : "<p>Payments aren't set up yet. Ask the bar staff.</p>"}
<p>After paying, slam the big button.<br>21+ only. Please drink responsibly.</p>
</div></body></html>`;
  return new Response(html, { headers: { "content-type": "text/html;charset=utf-8" } });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const ledger = env.LEDGER.get(env.LEDGER.idFromName("machine-1"));

    if (url.pathname === "/square/webhook" && request.method === "POST") {
      const body = await request.text();
      const given = request.headers.get("x-square-hmacsha256-signature") || "";
      const want = await hmacBase64(env.SQUARE_SIGNATURE_KEY || "", url.origin + url.pathname + body);
      if (!env.SQUARE_SIGNATURE_KEY || !sameString(given, want)) return new Response("bad signature", { status: 403 });

      let event;
      try { event = JSON.parse(body); } catch { return new Response("bad json", { status: 400 }); }
      const payment = event?.data?.object?.payment;
      if (!payment || payment.status !== "COMPLETED") return new Response("ignored");
      if (env.LOCATION_ID && payment.location_id !== env.LOCATION_ID) return new Response("other location");
      const cents = Number(payment.amount_money?.amount || 0);       // tips aren't counted
      const credits = creditsFor(cents, env);
      if (credits > 0) await ledger.add(payment.id, credits);
      return new Response("ok");
    }

    if (url.pathname === "/claim") {
      const n = await machineNonce(url, env, "claim");
      if (!n) return json({ error: "unauthorized" }, 401);
      const credits = await ledger.claim(n);
      if (credits === null) return json({ error: "nonce used" }, 409);
      return json({ credits, sig: await hmacHex(env.MACHINE_TOKEN, `credits:${n}:${credits}`) });
    }

    if (url.pathname === "/buy") return buyPage(env);

    if (url.pathname === "/config") {
      const n = await machineNonce(url, env, "config");
      if (!n) return json({ error: "unauthorized" }, 401);
      const link = env.LINK_SINGLE || env.LINK_BUNDLE ? url.origin + "/buy" : "";
      const price = env.PRICE_TEXT || "";
      return json({ link, price, sig: await hmacHex(env.MACHINE_TOKEN, `config:${n}:${link}|${price}`) });
    }

    return new Response("Pour Decisions payments are running.");
  },
};
