// Dragon Net Battle's room board: a Cloudflare Worker with a D1 database bound as DB (schema.sql). The handhelds
// find each other here; the fight itself goes straight between them (UDP, their addresses as STUN told them), or
// through Cloudflare's TURN server (the relay) when they cannot reach each other straight.
//
// The relay: a TURN key made in Cloudflare's dashboard (Realtime > TURN Server), its ID and API token given to this
// Worker as the variables TURN_KEY_ID and TURN_KEY_API_TOKEN (Settings > Variables and Secrets; the token as a secret).
//
//   GET  /turn    -> "user\tpassword" for the TURN server (valid 24 h), or nothing
//   POST /host    code (empty: a new one), name, pub (1/0), addr, laddr, raddr, ver   -> "OK <code>"  (again every ~10 s)
//   POST /close   code                                                        -> "OK"
//   GET  /rooms?ver=       the public rooms seen in the last 30 s: lines "code\tname\taddr\tladdr\traddr"
//   GET  /room?code=&ver=  that room (public or private): one such line, or nothing
//   POST /probe   code, name, addr, laddr       -> "OK <id>"  (a handheld that wants to reach the room: its address)
//   GET  /probes?code=&since=   the probes after `since`: lines "id\tname\taddr\tladdr"
//
// The online ranking (players and their battles over the internet; names unique, each kept by a secret token the
// handheld made):
//   POST /register name, token          -> "OK" | "TAKEN"   (a token that has a name already: that name renamed)
//   POST /beat     key, side, name, token  (a battle under way: each side again every ~20 s; key: the room's code,
//                                          the host's id and the fight's number, the same on both handhelds)
//   POST /report   key, side, name, token, out, fav   out: W won (a life bar at 0) / L lost / F left by its menu /
//                                          X its own connection dropped / D the rival gone
//   GET  /ranking            the 50 best by wins minus losses: lines "rank\tname\tfav\twins\tlosses\tfwins"
//   GET  /ranking?q=text     the players whose names have that text, with their ranks
// A battle is settled when both have said, or 90 s after the last word from either: wins only when both agree (or
// the loser says so); whoever left or went silent first: a loss, the other a "forfeit win" (not in the ranking).
// Answers are plain text (the handhelds read them with curl). Rooms of other versions are not shown.
const CODE_SET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
const now = () => Math.floor(Date.now() / 1000);
const clean = (s, n) => String(s ?? "").replace(/[^A-Za-z0-9_.:\-]/g, "").slice(0, n);
const text = (s, status = 200) => new Response(s, { status, headers: { "content-type": "text/plain; charset=utf-8", "cache-control": "no-store" } });

let migrated = false; // (a board made before: the relay address's column, the ranking's tables)
async function migrate(db) {
  if (migrated) return;
  migrated = true;
  try { await db.prepare("ALTER TABLE rooms ADD COLUMN raddr TEXT DEFAULT ''").run(); } catch (e) { /* (there already) */ }
  await db.prepare("CREATE TABLE IF NOT EXISTS players (name TEXT PRIMARY KEY COLLATE NOCASE, token TEXT, fav TEXT DEFAULT '', wins INTEGER DEFAULT 0, losses INTEGER DEFAULT 0, fwins INTEGER DEFAULT 0, created INTEGER, seen INTEGER)").run();
  await db.prepare("CREATE TABLE IF NOT EXISTS matches (key TEXT PRIMARY KEY, p0 TEXT DEFAULT '', p1 TEXT DEFAULT '', beat0 INTEGER DEFAULT 0, beat1 INTEGER DEFAULT 0, rep0 TEXT DEFAULT '', rep1 TEXT DEFAULT '', created INTEGER, settled INTEGER DEFAULT 0)").run();
}

// ---- the ranking ----
const cleanTok = s => String(s ?? "").replace(/[^A-Fa-f0-9]/g, "").slice(0, 64);
async function who(db, name, token) { // (the player, when the token is his)
  const p = await db.prepare("SELECT name, token FROM players WHERE name = ?").bind(name).first();
  return p && p.token === token && token.length >= 16 ? p : null;
}
async function add(db, name, col) {
  if (name) await db.prepare(`UPDATE players SET ${col} = ${col} + 1 WHERE name = ?`).bind(name).run();
}
// a battle's result from what both said (and when each was last heard); final: no more words will come
async function settle(db, m, t, final) {
  if (!m || m.settled) return;
  const r = [m.rep0 || "", m.rep1 || ""], b = [m.beat0 || 0, m.beat1 || 0], p = [m.p0, m.p1];
  const gone = c => c === "F" || c === "X";
  let res = null; // [what for side 0, what for side 1]: "wins", "losses", "fwins" or null
  if (r[0] && r[1]) {
    if (r[0] === "W" && r[1] === "L") res = ["wins", "losses"];
    else if (r[0] === "L" && r[1] === "W") res = ["losses", "wins"];
    else if (gone(r[0]) && !gone(r[1])) res = ["losses", "fwins"];
    else if (gone(r[1]) && !gone(r[0])) res = ["fwins", "losses"];
    else if (r[0] === "D" && r[1] === "D") { // (each saw the other go: the one heard last stayed)
      if (b[0] > b[1] + 20) res = ["fwins", "losses"];
      else if (b[1] > b[0] + 20) res = ["losses", "fwins"];
      else res = [null, null];
    } else res = [null, null]; // (what they said does not agree: nothing counted)
  } else if (final) {
    const k = r[0] ? 0 : r[1] ? 1 : -1, o = 1 - k;
    if (k < 0) res = [null, null];
    else {
      res = [null, null];
      if (r[k] === "W") { res[k] = "fwins"; res[o] = "losses"; }
      else if (r[k] === "L") { res[k] = "losses"; res[o] = "wins"; }
      else if (gone(r[k])) { res[k] = "losses"; res[o] = "fwins"; }
      else if (r[k] === "D" && b[k] > b[o] + 10) { res[k] = "fwins"; res[o] = "losses"; }
    }
  }
  if (!res) return;
  await db.prepare("UPDATE matches SET settled = 1 WHERE key = ?").bind(m.key).run();
  for (let s = 0; s < 2; s++) if (res[s] && p[s]) await add(db, p[s], res[s]);
}
async function settleOld(db, t) { // (the battles nobody has spoken of for 90 s)
  const r = await db.prepare("SELECT * FROM matches WHERE settled = 0 AND beat0 < ? AND beat1 < ? LIMIT 50").bind(t - 90, t - 90).all();
  for (const m of r.results) await settle(db, m, t, true);
  if (Math.random() < 0.05) await db.prepare("DELETE FROM matches WHERE created < ?").bind(t - 7 * 86400).run();
}

async function form(req) {
  const t = await req.text();
  return Object.fromEntries(new URLSearchParams(t));
}

export default {
  async fetch(req, env) {
    const url = new URL(req.url);
    const db = env.DB;
    const t = now();
    try {
      await migrate(db);
      if (req.method === "GET" && url.pathname === "/turn") {
        // (anything wrong: a line without a tab, which the handhelds take as "no relay", saying what)
        if (!env.TURN_KEY_ID || !env.TURN_KEY_API_TOKEN)
          return text("NO-TURN-VARIABLES: TURN_KEY_ID " + (env.TURN_KEY_ID ? "set" : "missing") + ", TURN_KEY_API_TOKEN " + (env.TURN_KEY_API_TOKEN ? "set" : "missing") + "\n");
        const id = String(env.TURN_KEY_ID).trim(), token = String(env.TURN_KEY_API_TOKEN).trim();
        const r = await fetch(`https://rtc.live.cloudflare.com/v1/turn/keys/${id}/credentials/generate-ice-servers`, {
          method: "POST",
          headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json" },
          body: JSON.stringify({ ttl: 86400 }),
        });
        const body = await r.text();
        let j = {};
        try { j = JSON.parse(body); } catch (e) { /* (not JSON) */ }
        const list = Array.isArray(j.iceServers) ? j.iceServers : [j.iceServers];
        const s = list.find(x => x && x.username && x.credential);
        return text(s ? s.username + "\t" + s.credential + "\n" : "TURN-ERROR " + r.status + ": " + body.replace(/\s+/g, " ").slice(0, 200) + "\n");
      }
      if (req.method === "POST" && url.pathname === "/host") {
        const f = await form(req);
        let code = clean(f.code, 5).toUpperCase();
        if (!code) {
          for (let k = 0; k < 10 && !code; k++) {
            let c = "";
            for (let i = 0; i < 5; i++) c += CODE_SET[Math.floor(Math.random() * CODE_SET.length)];
            const r = await db.prepare("SELECT code FROM rooms WHERE code = ? AND updated > ?").bind(c, t - 30).first();
            if (!r) code = c;
          }
        }
        await db.prepare("INSERT OR REPLACE INTO rooms (code, name, pub, addr, laddr, raddr, ver, updated) VALUES (?, ?, ?, ?, ?, ?, ?, ?)")
          .bind(code, clean(f.name, 12), f.pub === "1" ? 1 : 0, clean(f.addr, 24), clean(f.laddr, 24), clean(f.raddr, 24), parseInt(f.ver) || 0, t).run();
        if (Math.random() < 0.1) { // (now and then: old rooms and probes out)
          await db.prepare("DELETE FROM rooms WHERE updated < ?").bind(t - 600).run();
          await db.prepare("DELETE FROM probes WHERE t < ?").bind(t - 600).run();
        }
        return text("OK " + code + "\n");
      }
      if (req.method === "POST" && url.pathname === "/close") {
        const f = await form(req);
        await db.prepare("DELETE FROM rooms WHERE code = ?").bind(clean(f.code, 5).toUpperCase()).run();
        return text("OK\n");
      }
      if (req.method === "GET" && url.pathname === "/rooms") {
        const ver = parseInt(url.searchParams.get("ver")) || 0;
        const r = await db.prepare("SELECT code, name, addr, laddr, raddr FROM rooms WHERE pub = 1 AND ver = ? AND updated > ? ORDER BY updated DESC LIMIT 20")
          .bind(ver, t - 30).all();
        return text(r.results.map(x => [x.code, x.name, x.addr, x.laddr, x.raddr ?? ""].join("\t")).join("\n") + "\n");
      }
      if (req.method === "GET" && url.pathname === "/room") {
        const ver = parseInt(url.searchParams.get("ver")) || 0;
        const x = await db.prepare("SELECT code, name, addr, laddr, raddr FROM rooms WHERE code = ? AND ver = ? AND updated > ?")
          .bind(clean(url.searchParams.get("code"), 5).toUpperCase(), ver, t - 30).first();
        return text(x ? [x.code, x.name, x.addr, x.laddr, x.raddr ?? ""].join("\t") + "\n" : "\n");
      }
      if (req.method === "POST" && url.pathname === "/probe") {
        const f = await form(req);
        const r = await db.prepare("INSERT INTO probes (code, name, addr, laddr, t) VALUES (?, ?, ?, ?, ?)")
          .bind(clean(f.code, 5).toUpperCase(), clean(f.name, 12), clean(f.addr, 24), clean(f.laddr, 24), t).run();
        return text("OK " + (r.meta?.last_row_id ?? 0) + "\n");
      }
      if (req.method === "GET" && url.pathname === "/probes") {
        const r = await db.prepare("SELECT id, name, addr, laddr FROM probes WHERE code = ? AND id > ? AND t > ? ORDER BY id LIMIT 20")
          .bind(clean(url.searchParams.get("code"), 5).toUpperCase(), parseInt(url.searchParams.get("since")) || 0, t - 60).all();
        return text(r.results.map(x => [x.id, x.name, x.addr, x.laddr].join("\t")).join("\n") + "\n");
      }
      if (req.method === "POST" && url.pathname === "/register") {
        const f = await form(req), name = clean(f.name, 12), token = cleanTok(f.token);
        if (!name || token.length < 16) return text("BAD\n");
        const p = await db.prepare("SELECT name, token FROM players WHERE name = ?").bind(name).first();
        if (p) {
          if (p.token !== token) return text("TAKEN\n");
          if (p.name !== name) await db.prepare("UPDATE players SET name = ? WHERE token = ?").bind(name, token).run(); // (its capitals)
          await db.prepare("UPDATE players SET seen = ? WHERE token = ?").bind(t, token).run();
          return text("OK\n");
        }
        const mine = await db.prepare("SELECT name FROM players WHERE token = ?").bind(token).first();
        if (mine) await db.prepare("UPDATE players SET name = ?, seen = ? WHERE token = ?").bind(name, t, token).run(); // (a new name)
        else await db.prepare("INSERT INTO players (name, token, created, seen) VALUES (?, ?, ?, ?)").bind(name, token, t, t).run();
        return text("OK\n");
      }
      if (req.method === "POST" && (url.pathname === "/beat" || url.pathname === "/report")) {
        const f = await form(req), key = clean(f.key, 40), side = f.side === "1" ? 1 : 0, name = clean(f.name, 12);
        if (!key || !(await who(db, name, cleanTok(f.token)))) return text("BAD\n");
        await db.prepare("INSERT OR IGNORE INTO matches (key, created) VALUES (?, ?)").bind(key, t).run();
        await db.prepare(`UPDATE matches SET p${side} = ?, beat${side} = ? WHERE key = ? AND settled = 0`).bind(name, t, key).run();
        if (url.pathname === "/report") {
          const out = String(f.out ?? "").slice(0, 1);
          if (!"WLFXD".includes(out) || !out) return text("BAD\n");
          await db.prepare(`UPDATE matches SET rep${side} = ? WHERE key = ? AND settled = 0 AND rep${side} = ''`).bind(out, key).run();
          if (f.fav) await db.prepare("UPDATE players SET fav = ? WHERE name = ?").bind(String(f.fav).replace(/[^ -~]/g, "").slice(0, 31), name).run();
          await settle(db, await db.prepare("SELECT * FROM matches WHERE key = ?").bind(key).first(), t, false);
        }
        return text("OK\n");
      }
      if (req.method === "GET" && url.pathname === "/ranking") {
        await settleOld(db, t);
        const q = clean(url.searchParams.get("q"), 12);
        const base = "SELECT name, fav, wins, losses, fwins, RANK() OVER (ORDER BY wins - losses DESC, wins DESC) AS r FROM players WHERE wins + losses + fwins > 0";
        const r = q
          ? await db.prepare(`SELECT * FROM (${base}) WHERE name LIKE ? ORDER BY r LIMIT 30`).bind("%" + q + "%").all()
          : await db.prepare(`${base} ORDER BY r LIMIT 50`).all();
        return text(r.results.map(x => [x.r, x.name, (x.fav || "").replace(/\t/g, " "), x.wins, x.losses, x.fwins].join("\t")).join("\n") + "\n");
      }
      if (url.pathname === "/") {
        return text("Dragon Net Battle room board: running\n");
      }
      return text("not found\n", 404);
    } catch (e) {
      return text("ERROR " + e.message + "\n", 500);
    }
  },
};
