#!/usr/bin/env python3
"""
Home Assistant entities on the Hub (ha_bridge.c), end to end on the host test daemon:

 1. GET /api/ha/catalog is empty and not connected before any integration.
 2. ha_catalog over the WebSocket: refused when invalid; accepted, it is saved to
    config/ha_catalog.json and creates the "homeassistant" device with "<name>: <action>" commands.
 3. POST /api/ir-send of such a command (an HTTP worker, which waits): the integration's client
    gets ha_command and its ha_command_result is the answer: ok -> 200, ok false -> 502, no
    answer -> 504 after about 2 s.
 4. send_command over the WebSocket (the main loop, which cannot wait): acked at once, the
    ha_command still goes out.
 5. Only the client that sent the catalog may answer.
 6. The integration gone: 503 at once, the catalog and the device stay.
"""

import json
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness  # noqa: E402

PORT = 9351
failed = 0

ENTITIES = [
    {"key": "light.living", "domain": "light", "name": "Living lights", "area": "Living"},
    {"key": "cover.blinds", "domain": "cover", "name": "Blinds"},
    {"key": "scene.movie", "domain": "scene", "name": "Movie"},
]


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def ack_for(ws, msg_id, timeout=5.0):
    m, _ = ws.wait_for("ack", timeout, lambda f: f.get("msgId") == msg_id)
    return m


def ha_device(hub):
    st, r = hub.http_get("/api/devices")
    devs = r.get("devices") if isinstance(r, dict) else r
    return next((d for d in devs or [] if str(d.get("type", "")).lower() == "homeassistant"), None)


def post_async(hub, body, timeout=6.0):
    """POST /api/ir-send on a thread (it waits for the integration); returns a holder"""
    out = {}

    def run():
        t0 = time.time()
        out["st"], out["r"] = hub.http_post("/api/ir-send", body, timeout=timeout)
        out["secs"] = time.time() - t0

    th = threading.Thread(target=run)
    th.start()
    out["thread"] = th
    return out


def main():
    print("[-] Home Assistant entities (ha_catalog, ha_command, GET /api/ha/catalog)")
    with HubHarness(port=PORT) as hub:
        # 1. nothing yet
        st, r = hub.http_get("/api/ha/catalog")
        check(st == 200 and r.get("count") == 0 and r.get("connected") is False and r.get("max") == 64,
              "empty catalog before any integration", str((st, r)))
        check(ha_device(hub) is None, "no Home Assistant device before a catalog")

        ha = hub.ws()
        ha.wait_for("snapshot", 5)

        # 2. catalog
        ha.send_json({"action": "ha_catalog", "msgId": 1, "entities": [{"key": "climate.hall"}]})
        a = ack_for(ha, 1)
        check(a and a.get("ok") is False and a.get("code") == 400 and "not supported" in a.get("error", ""),
              "a domain the Hub does not support is refused", str(a))
        ha.send_json({"action": "ha_catalog", "msgId": 2, "entities": ENTITIES})
        a = ack_for(ha, 2)
        check(a and a.get("ok") is True and a.get("count") == 3, "catalog accepted", str(a))

        st, r = hub.http_get("/api/ha/catalog")
        check(st == 200 and r.get("connected") is True and r.get("count") == 3, "catalog connected, 3 entities", str(r))
        light = next((e for e in r.get("entities", []) if e.get("key") == "light.living"), {})
        cmds = {x.get("id"): x.get("command") for x in light.get("actions", [])}
        check(cmds.get("brightness_up") == "Living lights: Dim +" and len(cmds) == 5,
              "a light's five actions with their command names", str(cmds))

        saved = os.path.join(hub.data_dir, "config", "ha_catalog.json")
        try:
            with open(saved) as f:
                on_flash = json.load(f)
        except (OSError, ValueError) as e:
            on_flash = {"error": str(e)}
        check(len(on_flash.get("entities", [])) == 3, "catalog saved to config/ha_catalog.json", str(on_flash))

        dev = None
        for _ in range(20):
            dev = ha_device(hub)
            if dev:
                break
            time.sleep(0.1)
        names = sorted(c.get("name") for c in (dev or {}).get("commands", []))
        check(dev is not None and dev.get("name") == "Home Assistant", "the Home Assistant device exists", str(dev))
        check(len(names) == 9 and "Blinds: Stop" in names and "Movie: Run" in names,
              "one command per entity action", str(names))
        dev_id = str((dev or {}).get("id"))

        # its icon: compiled into the Hub, written with the first entities, served like an upload
        check((dev or {}).get("icon") == "custom_home_assistant.png", "the device has the Home Assistant icon",
              str((dev or {}).get("icon")))
        st, body = hub.http_get("/assets/icons/custom_home_assistant.png")
        check(st == 200, "the icon is served under /assets/icons", str(st))
        check(os.path.isfile(os.path.join(hub.data_dir, "custom_icons", "custom_home_assistant.png")),
              "the icon is in custom_icons, where hub_rf finds it for the remotes")

        # 3. an HTTP send waits for the answer
        ha.drain()
        job = post_async(hub, {"deviceId": dev_id, "command": "Living lights: Toggle"})
        ev, _ = ha.wait_for("ha_command", 3)
        check(ev and ev.get("key") == "light.living" and ev.get("action") == "toggle" and ev.get("requestId"),
              "ha_command reaches the integration", str(ev))
        ha.send_json({"action": "ha_command_result", "msgId": 3, "requestId": (ev or {}).get("requestId"), "ok": True})
        job["thread"].join()
        check(job.get("st") == 200 and job["r"].get("ok") is True, "answered ok: 200", str(job))
        a = ack_for(ha, 3)
        check(a and a.get("ok") is True, "ha_command_result acked", str(a))

        job = post_async(hub, {"deviceId": dev_id, "command": "Blinds: Open"})
        ev, _ = ha.wait_for("ha_command", 3)
        ha.send_json({"action": "ha_command_result", "msgId": 4, "requestId": (ev or {}).get("requestId"),
                      "ok": False, "error": "cover unavailable"})
        job["thread"].join()
        check(job.get("st") == 502 and "could not run" in str(job["r"].get("error", "")),
              "answered ok false: 502", str(job))

        job = post_async(hub, {"deviceId": dev_id, "command": "Movie: Run"})
        ev, _ = ha.wait_for("ha_command", 3)
        job["thread"].join()
        check(ev is not None and job.get("st") == 504 and 1.5 <= job.get("secs", 0) < 4,
              "no answer: 504 after about 2 s", str(job))

        # 4. the main loop does not wait
        other = hub.ws()
        other.wait_for("snapshot", 5)
        ha.drain()
        t0 = time.time()
        other.send_json({"action": "send_command", "msgId": 5, "deviceId": dev_id, "command": "Blinds: Close"})
        a = ack_for(other, 5)
        check(a and a.get("ok") is True and time.time() - t0 < 1.0, "send_command over the WebSocket acked at once", str(a))
        ev, _ = ha.wait_for("ha_command", 3)
        check(ev and ev.get("action") == "close", "and its ha_command went out", str(ev))

        # 5. only the catalog's client answers
        other.send_json({"action": "ha_command_result", "msgId": 6, "requestId": (ev or {}).get("requestId"), "ok": True})
        a = ack_for(other, 6)
        check(a and a.get("ok") is False and a.get("code") == 403, "another client cannot answer", str(a))
        ha.send_json({"action": "ha_command_result", "msgId": 7, "ok": True})
        a = ack_for(ha, 7)
        check(a and a.get("code") == 400, "a result without requestId is refused", str(a))
        other.close()

        # 6. the integration gone
        ha.close()
        time.sleep(0.3)
        t0 = time.time()
        st, r = hub.http_post("/api/ir-send", {"deviceId": dev_id, "command": "Living lights: On"})
        check(st == 503 and "not connected" in str(r.get("error", "")) and time.time() - t0 < 1.0,
              "no integration: 503 at once", str((st, r)))
        st, r = hub.http_get("/api/ha/catalog")
        check(r.get("connected") is False and r.get("count") == 3, "catalog kept, not connected", str(r))

        # a smaller catalog from a new connection: the removed entities' commands stay, unavailable
        ha2 = hub.ws()
        ha2.wait_for("snapshot", 5)
        ha2.send_json({"action": "ha_catalog", "msgId": 8, "entities": ENTITIES[:1]})
        a = ack_for(ha2, 8)
        check(a and a.get("ok") is True and a.get("count") == 1, "smaller catalog accepted", str(a))
        dev = ha_device(hub)
        movie = next((c for c in (dev or {}).get("commands", []) if c.get("name") == "Movie: Run"), {})
        check(len((dev or {}).get("commands", [])) == 9 and movie.get("unavailable") is True,
              "removed entity's commands kept, marked unavailable", str(movie))
        ha2.close()

    print("[%s] test_ha_entities_api: %d failure(s)" % ("+" if failed == 0 else "-", failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
