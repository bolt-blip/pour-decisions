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
  let bundles = {};
  try { bundles = JSON.parse(env.BUNDLES || "{}"); } catch { /* bad config: fall back to SHOT_PRICE */ }
  if (bundles[String(cents)]) return Number(bundles[String(cents)]);
  const shot = Number(env.SHOT_PRICE || 0);
  return shot > 0 ? Math.floor(cents / shot) : 0;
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

    if (url.pathname === "/config") {
      const n = await machineNonce(url, env, "config");
      if (!n) return json({ error: "unauthorized" }, 401);
      const link = env.PAYMENT_LINK || "", price = env.PRICE_TEXT || "";
      return json({ link, price, sig: await hmacHex(env.MACHINE_TOKEN, `config:${n}:${link}|${price}`) });
    }

    return new Response("Pour Decisions payments are running.");
  },
};
