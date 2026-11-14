#!/usr/bin/env python3
"""
OpenTycoon Deluxe - Neural Brain Bridge.

Replaces the old local llama host. Listens on 127.0.0.1:8085 and answers
POST /v1/decide with a structured strategic decision for an AI competitor,
produced by an OpenAI-compatible upstream (default: DeepSeek Web Proxy).

Wire format expected by the C++ side (src/ai/neural_bridge.cpp):
    {"action": "BUILD_FREIGHT"|"BUILD_PASSENGER"|"HOLD",
     "origin_id": int, "dest_id": int,
     "tracks": 1|2, "platform_length": 3..5,
     "topology": "...", "budget": int, "reasoning": "..."} 

The "phase":"plan" request (portal planning) expects {"corridors":[...]}.

Run:  python tools\\gemini_brain.py
Env:  OTT_BRAIN_PORT (default 8085)
      OTT_BRAIN_UPSTREAM (default http://127.0.0.1:9655/v1/chat/completions)
      OTT_BRAIN_MODEL (default deepseek-reasoner)
      OTT_BRAIN_API_KEY (default deepseek-proxy)
      OTT_BRAIN_BACKEND (default deepseek-proxy)
      OTT_BRAIN_TIMEOUT (default 90)
"""

import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(os.environ.get("OTT_BRAIN_PORT", "8085"))
UPSTREAM = os.environ.get("OTT_BRAIN_UPSTREAM", "http://127.0.0.1:9655/v1/chat/completions")
MODEL = os.environ.get("OTT_BRAIN_MODEL", "deepseek-reasoner")
API_KEY = os.environ.get("OTT_BRAIN_API_KEY", "deepseek-proxy")
UPSTREAM_TIMEOUT = float(os.environ.get("OTT_BRAIN_TIMEOUT", "90"))
LOG_PATH = os.environ.get("OTT_BRAIN_LOG", "gemini_brain.log")
BACKEND = os.environ.get("OTT_BRAIN_BACKEND", "deepseek-proxy")
BRAIN_MODE = os.environ.get("OTT_BRAIN_MODE", "auto")  # auto|local|remote

STAINS = {}  # pair -> attempts, guards against infinite rebuild loops
BUDGET_COOLDOWN = {}  # (o,d) -> monotonic timestamp; avoid re-picking pairs that just budget-rejected
RATE_LIMIT_UNTIL = 0.0  # monotonic timestamp: fast-HOLD while upstream is 429'ing

DECIDE_SYSTEM = """You are the dispatcher of a railway company in OpenTTD.
You receive a JSON world snapshot. Your ONLY job is to pick ONE profitable
pair of nodes (or answer HOLD).

Inputs offered:
- "self": your finances {money, loan, max_loan, available, infinite_money,
  built_freight_lines, built_passenger_lines}. "available" = cash you can
  deploy now (money + remaining loan headroom). NEVER pick a pair you cannot fund.
  If infinite_money==true the budget is unlimited: never answer HOLD for money reasons.
- "valid_pairs": freight, origin = producing industry, dest = consuming industry.
  Order BUILD_FREIGHT. Each has dist, est_cost (rough loop cost), affordable (bool vs self.available),
  and hub (true when one end already has a station of ours).
- "passenger_pairs": origin/dest are TOWN IDs. Order BUILD_PASSENGER. Has est_cost/affordable/hub too.
- "cargo_chains": {src, hub, dst, in_cargo, out_cargo, dist_in, dist_out}. The hub
  accepts in_cargo and produces out_cargo. Prefer routing both legs through the
  SAME station at the hub (shared node for throughput) instead of duplicating
  stations at the hub. When a chain exists, feeding the hub enables its output.

Rules:
- Never invent ids: origin_id/dest_id must come from one of the two arrays.
- BUDGET FIRST: pick a pair where affordable==true and est_cost <= self.available.
  If affordable freight exists, do NOT pick unaffordable freight. If nothing affordable
  exists at all (freight and passenger), answer HOLD with "saving for affordable pair".
  EXCEPTION: if self.infinite_money==true, budget never blocks you - always pick a pair.
- Prefer short "dist" / low "est_cost" when money is tight or no big margin.
- If valid_pairs is empty, or every freight pair is BLOCKED, you MUST pick an
  affordable pair from passenger_pairs instead of answering HOLD (if any affordable).
- Prefer passengers when two towns are close and nearby freight is BLOCKED or unaffordable.
- BALANCE THE NETWORK: if built_passenger_lines is well below built_freight_lines,
  answer BUILD_PASSENGER for this round even when a freight pair is also affordable.
  A company that only runs freight never serves its towns.
- GROW THE NETWORK: prefer a pair with hub=true. It hangs on a station that already
  exists, so the corridor is short and almost always buildable. A pair with
  hub=false needs a fresh corridor through the wild and usually fails.
- If recent_construction_feedback marks a pair as BLOCKED, never pick it again.
- tracks: 2 for a two-way line, 1 if money is tight (default 1).
- platform_length follows the haul: 3 for short hops, 4 for 90-150 tiles,
  5 for anything longer. Two wagons on a 200-tile run lose money.
- If you target a hub that already serves another route, say so in reasoning;
  the builder will try to reuse that station.

Answer with ONE JSON object, no markdown, no prose:
{"action":"BUILD_FREIGHT","origin_id":N,"dest_id":M,"tracks":1,"platform_length":3,"topology":"LOOP_CIRCUIT","budget":200000,"reasoning":"short reason"}
or
{"action":"BUILD_PASSENGER","origin_id":TOWN_A,"dest_id":TOWN_B,"tracks":1,"platform_length":3,"reasoning":"short reason"}
or
{"action":"HOLD","reasoning":"short reason"}"""

PLAN_SYSTEM = """You are a railway surveyor in OpenTTD. You receive JSON describing two
station portals and the required track directions. Reply with ONE JSON object,
no markdown, no prose, containing a "corridors" array of at least 2 routes
between the portals, each route a list of [x,y] waypoints on open terrain:
{"corridors":[{"name":"outbound","waypoints":[[x,y],[x,y]]}]}"""


def log(message):
    line = "[%s] %s\n" % (time.strftime("%H:%M:%S"), message)
    sys.stderr.write(line)
    sys.stderr.flush()
    try:
        with open(LOG_PATH, "a", encoding="utf-8") as fh:
            fh.write(line)
    except OSError:
        pass


def extract_json_object(text):
    """Pull the first balanced {...} block out of a model response."""
    if not text:
        return None
    fenced = re.search(r"```(?:json)?\s*(.+?)```", text, re.S)
    if fenced:
        text = fenced.group(1)
    start = text.find("{")
    if start < 0:
        return None
    depth = 0
    in_str = False
    esc = False
    for i in range(start, len(text)):
        ch = text[i]
        if in_str:
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                try:
                    return json.loads(text[start:i + 1])
                except json.JSONDecodeError:
                    return None
    return None


def salvage_fields(text):
    """Recover decision fields from a reply truncated mid-JSON.

    The upstream model sometimes writes a long "reasoning" string and gets cut
    off before the closing brace. Losing a perfectly good route decision to a
    cosmetic truncation is silly, so the head of the object is scanned as-is.
    """
    if not text:
        return None
    out = {}
    for key in ("action", "origin_id", "dest_id", "tracks", "platform_length", "topology"):
        m = re.search(r'"%s"\s*:\s*("?[^",}\s]+"?)' % key, text)
        if m:
            out[key] = m.group(1).strip('"')
    if "action" not in out:
        return None
    if out.get("action", "").upper() != "HOLD" and ("origin_id" not in out or "dest_id" not in out):
        return None
    m = re.search(r'"reasoning"\s*:\s*"(.*)', text, re.S)
    if m:
        out["reasoning"] = m.group(1).split('"')[0][:200]
    return out


def call_upstream(system_prompt, user_payload, force_json=True, timeout=None):
    body = {
        "model": MODEL,
        "messages": [
            {"role": "system", "content": system_prompt},
            {"role": "user", "content": user_payload},
        ],
        "temperature": 0.2,
        # 1024 tokens truncated long reason fields mid-JSON and every such
        # answer died in the parser: the bridge retried and answered HOLD.
        "max_tokens": 3072,
    }
    if force_json:
        body["response_format"] = {"type": "json_object"}
    data = json.dumps(body).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    if API_KEY:
        headers["Authorization"] = "Bearer %s" % API_KEY
    req = urllib.request.Request(UPSTREAM, data=data, headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=timeout or UPSTREAM_TIMEOUT) as resp:
        raw = resp.read().decode("utf-8", errors="replace")
    parsed = json.loads(raw)
    msg = parsed["choices"][0]["message"]
    content = msg.get("content")
    # deepseek-reasoner may put the answer in content, with reasoning in
    # reasoning_content; some proxies return content as null/empty — fall back
    # to reasoning_content so salvage/extract still have something to scan.
    if not content:
        content = msg.get("reasoning_content") or msg.get("reasoning") or ""
    return content, parsed.get("usage", {})


def normalize_pair_pool(world):
    """Return (pair -> (kind, dist), blocked) from the world snapshot."""
    pool = {}
    for pair in world.get("valid_pairs") or []:
        try:
            pool[(int(pair["origin_id"]), int(pair["dest_id"]))] = ("freight", int(pair.get("dist", 0)))
        except (KeyError, TypeError, ValueError):
            continue
    for pair in world.get("passenger_pairs") or []:
        try:
            pool.setdefault((int(pair["origin_id"]), int(pair["dest_id"])),
                            ("passenger", int(pair.get("dist", 0))))
        except (KeyError, TypeError, ValueError):
            continue
    blocked = set()
    for fb in world.get("recent_construction_feedback") or []:
        status = str(fb.get("status", "")).upper()
        # BLOCKED: the route failed. IN_PROGRESS: the route is being built
        # right now - picking it again would just waste a decision.
        if status in ("BLOCKED", "IN_PROGRESS"):
            blocked.add((int(fb.get("origin_id", -1)), int(fb.get("dest_id", -1))))
    return pool, blocked


def local_decide(world):
    """Deterministic Iceman/OpenCode fallback: budget-first, affordable, short, chain-aware."""
    pool, blocked = normalize_pair_pool(world)
    self_info = world.get("self") or {}
    available = int(self_info.get("available") or 0)
    money = int(self_info.get("money") or 0)
    funds = available if available > 0 else money
    # Infinite money mode: the budget gate is meaningless, treat everything as affordable.
    infinite = bool(self_info.get("infinite_money"))
    if infinite:
        funds = 0
    now = time.monotonic()
    # expire cooldowns
    for k in [k for k, t in BUDGET_COOLDOWN.items() if t <= now]:
        BUDGET_COOLDOWN.pop(k, None)

    chains = world.get("cargo_chains") or []
    hub_ids = set()
    for ch in chains:
        try:
            hub_ids.add(int(ch["hub"]))
        except Exception:
            pass

    def candidates(pairs, kind):
        out = []
        for p in pairs or []:
            try:
                o, d = int(p["origin_id"]), int(p["dest_id"])
                if (o, d) in blocked or (o, d) not in pool:
                    continue
                if BUDGET_COOLDOWN.get((o, d), 0) > now:
                    continue
                dist = int(p.get("dist", 9999))
                est_ctx = int(p.get("est_cost") or (dist * 800 + 160000))
                # conservative: real path cost often exceeds chebyshev*800; require margin
                est = int(max(est_ctx, dist * 900 + 180000) * 1.1)
                aff = bool(p.get("affordable", True)) and (funds <= 0 or est <= funds)
                if infinite:
                    aff = True
                out.append((o, d, dist, est, aff, kind, p))
            except Exception:
                continue
        # Pairs that hang on a station we already own come first: their
        # corridor is short and almost always buildable, while a pair
        # without a hub needs a fresh track through the wild.
        out.sort(key=lambda c: (0 if c[6].get("hub") else 1, c[2]))
        return out

    freight = candidates(world.get("valid_pairs"), "freight")
    pax = candidates(world.get("passenger_pairs"), "passenger")
    aff_f = [c for c in freight if c[4]]
    aff_p = [c for c in pax if c[4]]

    # Balance the network: a company that only runs freight never serves its
    # towns. If the passenger network lags behind the freight network, take a
    # passenger line even when a freight line is also affordable.
    built_f = int(self_info.get("built_freight_lines") or 0)
    built_p = int(self_info.get("built_passenger_lines") or 0)
    pax_deficit = built_f - built_p

    def hub_bonus(o, d, kind):
        if kind != "freight":
            return 0
        b = 0
        if d in hub_ids: b -= 10  # prefer feeding a hub (dest is hub)
        if o in hub_ids: b -= 5
        return b

    def pick(lst):
        return sorted(lst, key=lambda c: (c[3], c[2] + hub_bonus(c[0], c[1], c[5]), c[2]))[0]

    choice = None
    if aff_p and pax_deficit >= 1:
        # Passenger network is behind: build a passenger line now.
        choice = pick(aff_p)
    elif aff_f:
        choice = pick(aff_f)
    elif aff_p:
        choice = pick(aff_p)
    elif freight or pax:
        return {"action": "HOLD", "source": "iceman-local",
                "reasoning": "saving for affordable pair (available=%d)" % funds}
    else:
        return {"action": "HOLD", "source": "iceman-local", "reasoning": "no valid pairs available"}

    o, d, dist, est, aff, kind, raw = choice
    action = "BUILD_PASSENGER" if kind == "passenger" else "BUILD_FREIGHT"
    plat = 3 if dist <= 90 else (4 if dist <= 150 else 5)
    tracks = 1 if (not infinite and funds > 0 and est > funds * 0.7) else 2
    hub_note = ""
    if kind == "freight" and (o in hub_ids or d in hub_ids):
        hub_note = " hub-reuse target" if d in hub_ids else " hub-adjacent"
    # pre-stain: if builder later budget-rejects this, we'll cool it down via repeated picks
    BUDGET_COOLDOWN[(o, d)] = now + 45.0
    return {
        "action": action, "origin_id": o, "dest_id": d,
        "tracks": tracks, "platform_length": plat,
        "topology": "LOOP_CIRCUIT", "budget": max(est, 200000),
        "reasoning": ("iceman-local: %s dist=%d est=%d%s" % (kind, dist, est, hub_note))[:200],
        "source": "iceman-local", "_dist": dist, "_tokens": 0,
    }


def decide(world):
    pool, blocked = normalize_pair_pool(world)
    user = json.dumps(world, ensure_ascii=False)
    content, usage = call_upstream(DECIDE_SYSTEM, user, timeout=55)
    decision = extract_json_object(content)

    if decision is None:
        decision = salvage_fields(content)
        if decision is None:
            log("PARSE_FAIL raw=%r" % content[:240])
            return {"action": "HOLD", "source": "deepseek", "reasoning": "cloud model returned unparseable output"}
        log("PARSE_SALVAGE action=%s" % decision.get("action"))

    action = str(decision.get("action", "HOLD")).upper()
    if action == "HOLD":
        return {"action": "HOLD", "source": "deepseek", "reasoning": str(decision.get("reasoning", ""))[:200]}

    try:
        origin = int(decision.get("origin_id", -1))
        dest = int(decision.get("dest_id", -1))
    except (TypeError, ValueError):
        return {"action": "HOLD", "source": "deepseek", "reasoning": "cloud model returned non-numeric ids"}

    if (origin, dest) not in pool:
        reveresed = (dest, origin) in pool
        if reveresed:
            origin, dest = dest, origin
        else:
            log("INVALID_PAIR %s->%s not in valid_pairs (action reused)" % (origin, dest))
            return {"action": "HOLD", "source": "deepseek", "reasoning": "model picked a pair outside valid_pairs"}

    if (origin, dest) in blocked:
        log("BLOCKED_PAIR %s->%s" % (origin, dest))
        return {"action": "HOLD", "source": "deepseek", "reasoning": "model picked a pair marked BLOCKED"}

    if action not in ("BUILD_FREIGHT", "BUILD_PASSENGER"):
        action = "BUILD_FREIGHT"

    kind, dist = pool[(origin, dest)]
    if kind == "passenger":
        action = "BUILD_PASSENGER"
    elif action == "BUILD_PASSENGER":
        action = "BUILD_FREIGHT"

    return {
        "action": action,
        "origin_id": origin,
        "dest_id": dest,
        "tracks": max(1, min(2, int(decision.get("tracks", 2) or 2))),
        "platform_length": max(3, min(5, int(decision.get("platform_length", 4) or 4))),
        "topology": str(decision.get("topology") or "LOOP_CIRCUIT")[:32],
        "budget": max(0, int(decision.get("budget", 200000) or 0)),
        "reasoning": str(decision.get("reasoning", ""))[:200],
        "source": "deepseek",
        "_dist": dist,
        "_tokens": usage.get("total_tokens", 0),
    }


class BrainHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        log("HTTP %s" % (fmt % args))

    def _json(self, payload, code=200):
        blob = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        try:
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(blob)))
            self.end_headers()
            self.wfile.write(blob)
        except (ConnectionResetError, BrokenPipeError, ConnectionAbortedError, OSError):
            # Игрок отвалился, пока мы формировали ответ — не роняем мост.
            pass

    def do_GET(self):
        if self.path in ("/health", "/"):
            self._json({"status": "ONLINE", "backend": BACKEND, "model": MODEL,
                        "mode": BRAIN_MODE, "upstream": UPSTREAM})
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        global RATE_LIMIT_UNTIL
        length = int(self.headers.get("Content-Length", "0") or 0)
        raw = self.rfile.read(length) if length else b""
        started = time.time()
        try:
            world = json.loads(raw.decode("utf-8", errors="replace") or "{}")
        except json.JSONDecodeError:
            self._json({"action": "HOLD", "source": "deepseek", "reasoning": "bridge: bad JSON request"}, 400)
            return

        is_plan = str(world.get("phase", "")).lower() == "plan"
        try:
            if is_plan:
                content, usage = call_upstream(PLAN_SYSTEM, json.dumps(world, ensure_ascii=False), timeout=85)
                parsed = extract_json_object(content)
                if not parsed or "corridors" not in parsed:
                    log("PLAN_PARSE_FAIL raw=%r" % content[:200])
                    self._json({"corridors": []})
                    return
                log("PLAN ok corridors=%d in %.1fs" % (len(parsed["corridors"]), time.time() - started))
                self._json(parsed)
                return

            if BRAIN_MODE == "local":
                result = local_decide(world)
                result.setdefault("source", "iceman-local")
                log("DECIDE_LOCAL %s %s->%s dist=%s | %s" % (
                    result.get("action"), result.get("origin_id", "-"), result.get("dest_id", "-"),
                    result.get("_dist", "-"), result.get("reasoning", "")[:90]))
                self._json(result)
                return

            if time.monotonic() < RATE_LIMIT_UNTIL:
                result = local_decide(world)
                result.setdefault("source", "iceman-local")
                self._json(result)
                return

            result = decide(world)
            elapsed = time.time() - started
            log("DECIDE %s %s->%s dist=%s tokens=%s in %.1fs | %s" % (
                result.get("action"), result.get("origin_id", "-"), result.get("dest_id", "-"),
                result.get("_dist", "-"), result.get("_tokens", 0), elapsed,
                result.get("reasoning", "")[:90]))
            self._json(result)
        except urllib.error.HTTPError as exc:
            log("UPSTREAM_ERR HTTP %s %s" % (exc.code, exc.reason))
            if exc.code == 429:
                RATE_LIMIT_UNTIL = max(RATE_LIMIT_UNTIL, time.monotonic() + 20.0)
            try:
                result = local_decide(world)
                result["reasoning"] = (("local fallback after upstream %s: " % exc.code) + str(result.get("reasoning","")))[:200]
                self._json(result)
            except Exception:
                self._json({"action": "HOLD", "source": "iceman-local", "reasoning": "upstream error; local fallback failed"})
        except urllib.error.URLError as exc:
            log("UPSTREAM_ERR %s" % exc)
            try:
                result = local_decide(world)
                self._json(result)
            except Exception:
                self._json({"action": "HOLD", "source": "iceman-local", "reasoning": "upstream unreachable"})
        except Exception as exc:  # noqa: BLE001 - bridge must never kill the game loop
            log("BRIDGE_ERR %s: %s" % (type(exc).__name__, exc))
            try:
                result = local_decide(world)
                self._json(result)
            except Exception:
                self._json({"action": "HOLD", "source": "iceman-local", "reasoning": "bridge error: %s" % exc})


def main():
    log("Neural brain bridge on 127.0.0.1:%d -> %s (%s, backend=%s)" % (PORT, UPSTREAM, MODEL, BACKEND))
    try:
        probe_headers = {"Authorization": "Bearer %s" % API_KEY} if API_KEY else {}
        probe_req = urllib.request.Request(UPSTREAM.rsplit("/chat/completions", 1)[0] + "/models",
                                           headers=probe_headers)
        probe = urllib.request.urlopen(probe_req, timeout=6)
        ids = [m.get("id") for m in json.loads(probe.read().decode("utf-8")).get("data", [])]
        log("upstream online, %d models, target present=%s" % (len(ids), MODEL in ids))
    except Exception as exc:  # noqa: BLE001
        log("WARNING upstream probe failed: %s" % exc)
    ThreadingHTTPServer(("127.0.0.1", PORT), BrainHandler).serve_forever()


if __name__ == "__main__":
    main()
