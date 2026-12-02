#!/usr/bin/env python3
"""
Home Assistant entities on the Hub (ha_bridge.c), end to end on the host test daemon. The
commands are on their own transport, "ha" ({"transport": "ha", "entityId", "action"}, no code):

 1. The first test build's device (type "homeassistant", keyCode "HA:<entity>:<action>") is
    converted at load: same id, same command names, the transport's form.
 2. No integration connected: POST /api/ir-send answers 503 "Home Assistant not connected"; an
    activity step on the device is not sent and is reported like other unsent steps.
 3. ha_catalog over the WebSocket: refused when invalid; accepted, it is saved and the Home
    Assistant device gets one command per entity action; commands whose entity is not exported
    stay, marked unavailable.
 4. POST /api/ir-send waits for the integration's answer: ok 200, ok false 502, none 504;
    send_command over the WebSocket (the main loop) does not wait. Only the catalog's client answers.
 5. The integration is the source of these commands: a rename is allowed (the entity stays), a
    code, a new command, an import or the deletion of an exported command is refused; a command
    whose entity left the export can be deleted.
 6. A combined device lists "ha" and adds a command for an exported entity and action; it is sent
    to the integration like the Home Assistant device's own. A combined device without "ha" gets
    it with its first Home Assistant command.
 7. The Home Assistant device is managed by the integration: its type and transports cannot be
    changed and no other device takes its type (400); its name can. Deleted on the Hub, it comes
    back with the same id at the next catalog (recorded in ha_catalog.json), never as a second one.
"""

import json
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import SAMPLE_CONFIG, HubHarness  # noqa: E402

PORT = 9351
failed = 0
HA_ID = "50"
COMBINED_ID = "51"
COMBINED_IR_ID = "52"

ENTITIES = [
    {"key": "light.living", "domain": "light", "name": "Living lights", "area": "Living"},
    {"key": "cover.blinds", "domain": "cover", "name": "Blinds"},
    {"key": "scene.movie", "domain": "scene", "name": "Movie"},
]

OLD_DEVICE = {
    "id": HA_ID, "name": "Home Assistant", "type": "homeassistant", "icon": "home",
    "commands": [
        {"name": "Living lights: Toggle", "keyCode": "HA:light.living:toggle", "raw": "HA:light.living:toggle"},
        {"name": "Old switch: On", "keyCode": "HA:switch.old:turn_on", "raw": "HA:switch.old:turn_on"},
    ],
}
COMBINED = {
    "id": COMBINED_ID, "name": "Living", "type": "Combined", "transports": ["ir", "ha"], "controlPort": 7,
    "commands": [{"name": "PowerToggle", "transport": "ir",
                  "keyCode": "0000 006D 0000 0022 0156 00AB 0016 0015 0016 0015"}],
}
COMBINED_IR = {
    "id": COMBINED_IR_ID, "name": "Bedroom", "type": "Combined", "transports": ["ir"], "controlPort": 7,
    "commands": [{"name": "PowerToggle", "transport": "ir", "keyCode": "0000 006D 0000 0022 0156 00AB 0016 0015"}],
}
ACTIVITY = {"id": "90", "name": "HA test", "type": "Custom", "order": 9,
            "startSequence": [{"type": "Command", "command": "Living lights: Toggle", "deviceId": HA_ID}],
            "stopSequence": []}


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def config_files():
    with open(os.path.join(SAMPLE_CONFIG, "devices.json")) as f:
        devices = json.load(f)
    devices["devices"] = [d for d in devices["devices"] if str(d.get("id")) not in (HA_ID, COMBINED_ID, COMBINED_IR_ID)]
    devices["devices"] += [OLD_DEVICE, COMBINED, COMBINED_IR]
    with open(os.path.join(SAMPLE_CONFIG, "activities.json")) as f:
        activities = json.load(f)
    activities["activities"].append(ACTIVITY)
    return {"devices.json": devices, "activities.json": activities}


def ack_for(ws, msg_id, timeout=5.0):
    m, _ = ws.wait_for("ack", timeout, lambda f: f.get("msgId") == msg_id)
    return m


def device(hub, dev_id):
    st, r = hub.http_get("/api/devices")
    devs = r.get("devices") if isinstance(r, dict) else r
    return next((d for d in devs or [] if str(d.get("id")) == dev_id), None)


def command(dev, name):
    return next((c for c in (dev or {}).get("commands", []) if c.get("name") == name), None)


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


def answer(ws, msg_id, ok=True, error=None):
    """The next ha_command, answered; returns it"""
    ev, _ = ws.wait_for("ha_command", 3)
    res = {"action": "ha_command_result", "msgId": msg_id, "requestId": (ev or {}).get("requestId"), "ok": ok}
    if error:
        res["error"] = error
    ws.send_json(res)
    return ev


def main():
    print("[-] Home Assistant entities on the \"ha\" transport (ha_catalog, ha_command, GET /api/ha/catalog)")
    with HubHarness(port=PORT, extra_config_files=config_files()) as hub:
        # 1. the first test build's device, converted
        dev = device(hub, HA_ID)
        check(dev is not None and dev.get("type") == "HomeAssistant" and dev.get("name") == "Home Assistant",
              "the first test build's device is loaded as type HomeAssistant, same id and name", str(dev))
        c = command(dev, "Living lights: Toggle")
        check(c is not None and c.get("transport") == "ha" and c.get("entityId") == "light.living"
              and c.get("action") == "toggle" and "keyCode" not in c and "raw" not in c,
              "its commands keep their names, in the transport's form", str(c))
        check(command(dev, "Old switch: On") is not None, "every command kept", str((dev or {}).get("commands")))

        # 2. no integration: 503, and an activity step is reported as not sent
        st, r = hub.http_post("/api/ir-send", {"deviceId": HA_ID, "command": "Living lights: Toggle"})
        check(st == 503 and r.get("error") == "Home Assistant not connected",
              "no integration: 503 Home Assistant not connected", str((st, r)))
        ws = hub.ws()
        ws.wait_for("snapshot", 5)
        hub.http_post("/api/activity", {"activity": "90"})
        m, frames = ws.wait_for("activity_progress", 10, lambda m: m.get("desc") == "Transition completed")
        errs = [f.get("error") for f in frames if f.get("type") == "activity_progress" and f.get("error")]
        check(m is not None and (m.get("failedSteps") or 0) >= 1 and -1101 in errs,
              "an activity step without the integration is not sent and is reported", str((m, errs)))
        hub.http_post("/api/poweroff", {})
        ws.close()

        # 3. the catalog
        st, r = hub.http_get("/api/ha/catalog")
        check(st == 200 and r.get("count") == 0 and r.get("connected") is False and r.get("max") == 64,
              "empty catalog before any integration", str((st, r)))
        ha = hub.ws()
        ha.wait_for("snapshot", 5)
        ha.send_json({"action": "ha_catalog", "msgId": 1, "entities": [{"key": "climate.hall"}]})
        a = ack_for(ha, 1)
        check(a and a.get("ok") is False and a.get("code") == 400 and "not supported" in a.get("error", ""),
              "a domain the Hub does not support is refused", str(a))
        ha.send_json({"action": "ha_catalog", "msgId": 2, "entities": ENTITIES})
        a = ack_for(ha, 2)
        check(a and a.get("ok") is True and a.get("count") == 3, "catalog accepted", str(a))
        st, r = hub.http_get("/api/ha/catalog")
        light = next((e for e in r.get("entities", []) if e.get("key") == "light.living"), {})
        cmds = {x.get("id"): x.get("command") for x in light.get("actions", [])}
        check(r.get("connected") is True and cmds.get("brightness_up") == "Living lights: Dim +" and len(cmds) == 5,
              "catalog connected, a light's five actions with their command names", str(r))
        try:
            with open(os.path.join(hub.data_dir, "config", "ha_catalog.json")) as f:
                on_flash = json.load(f)
        except (OSError, ValueError) as e:
            on_flash = {"error": str(e)}
        check(len(on_flash.get("entities", [])) == 3, "catalog saved to config/ha_catalog.json", str(on_flash))

        dev = None
        for _ in range(20):
            dev = device(hub, HA_ID)
            if dev and len(dev.get("commands", [])) >= 10:
                break
            time.sleep(0.1)
        names = sorted(c.get("name") for c in (dev or {}).get("commands", []))
        check(len(names) == 10 and names.count("Living lights: Toggle") == 1 and "Blinds: Stop" in names
              and "Movie: Run" in names, "one command per entity action, the converted one kept once", str(names))
        check(all(c.get("transport") == "ha" and c.get("entityId") and not c.get("keyCode")
                  for c in (dev or {}).get("commands", [])), "every command on the ha transport, no code")
        check((command(dev, "Old switch: On") or {}).get("unavailable") is True,
              "a command whose entity is not exported: unavailable")
        check((dev or {}).get("icon") == "custom_home_assistant.png", "the device has the Home Assistant icon",
              str((dev or {}).get("icon")))
        st, _ = hub.http_get("/assets/icons/custom_home_assistant.png")
        check(st == 200 and os.path.isfile(os.path.join(hub.data_dir, "custom_icons", "custom_home_assistant.png")),
              "the icon is served under /assets/icons and is in custom_icons, for hub_rf", str(st))

        # 4. sending
        ha.drain()
        job = post_async(hub, {"deviceId": HA_ID, "command": "Living lights: Toggle"})
        ev = answer(ha, 3)
        job["thread"].join()
        check(ev and ev.get("key") == "light.living" and ev.get("action") == "toggle",
              "ha_command reaches the integration", str(ev))
        check(job.get("st") == 200 and job["r"].get("ok") is True, "answered ok: 200", str(job))
        job = post_async(hub, {"deviceId": HA_ID, "command": "Blinds: Open"})
        answer(ha, 4, ok=False, error="cover unavailable")
        job["thread"].join()
        check(job.get("st") == 502 and "could not run" in str(job["r"].get("error", "")), "answered ok false: 502", str(job))
        job = post_async(hub, {"deviceId": HA_ID, "command": "Movie: Run"})
        ev, _ = ha.wait_for("ha_command", 3)
        job["thread"].join()
        check(ev is not None and job.get("st") == 504 and 1.5 <= job.get("secs", 0) < 4,
              "no answer: 504 after about 2 s", str(job))
        st, r = hub.http_post("/api/ir-send", {"deviceId": HA_ID, "command": "Old switch: On"})
        check(st == 404, "an unavailable command: 404", str((st, r)))
        other = hub.ws()
        other.wait_for("snapshot", 5)
        ha.drain()
        t0 = time.time()
        other.send_json({"action": "send_command", "msgId": 5, "deviceId": HA_ID, "command": "Blinds: Close"})
        a = ack_for(other, 5)
        check(a and a.get("ok") is True and time.time() - t0 < 1.0, "send_command over the WebSocket acked at once", str(a))
        ev, _ = ha.wait_for("ha_command", 3)
        check(ev and ev.get("action") == "close", "and its ha_command went out", str(ev))
        other.send_json({"action": "ha_command_result", "msgId": 6, "requestId": (ev or {}).get("requestId"), "ok": True})
        a = ack_for(other, 6)
        check(a and a.get("ok") is False and a.get("code") == 403, "another client cannot answer", str(a))
        other.close()

        # 5. the integration is the source of these commands
        st, r = hub.http_post("/api/command-save", {"deviceId": HA_ID, "oldName": "Blinds: Open", "name": "Open blinds"})
        c = command(device(hub, HA_ID), "Open blinds")
        check(st == 200 and c and c.get("entityId") == "cover.blinds" and c.get("action") == "open",
              "a rename keeps the entity", str((st, r, c)))
        ha.drain()
        job = post_async(hub, {"deviceId": HA_ID, "command": "Open blinds"})
        ev = answer(ha, 7)
        job["thread"].join()
        check(ev and ev.get("action") == "open" and job.get("st") == 200, "the renamed command is sent", str((ev, job)))
        ha.send_json({"action": "ha_catalog", "msgId": 8, "entities": ENTITIES})
        ack_for(ha, 8)
        time.sleep(0.3)
        dev = device(hub, HA_ID)
        check(command(dev, "Open blinds") and not command(dev, "Blinds: Open"),
              "the next catalog keeps the new name", str([c.get("name") for c in (dev or {}).get("commands", [])]))
        st, r = hub.http_post("/api/command-save", {"deviceId": HA_ID, "name": "Open blinds",
                                                    "raw": "0000 006D 0000 0022 0156 00AB"})
        check(st == 400 and "come from the integration" in str(r.get("error")), "a code on a Home Assistant command: 400",
              str((st, r)))
        st, r = hub.http_post("/api/command-save", {"deviceId": HA_ID, "name": "My own", "transport": "ha",
                                                    "entityId": "light.living", "action": "turn_on"})
        check(st == 400, "a new command on the Home Assistant device: 400", str((st, r)))
        st, r = hub.http_post("/api/commands-batch", {"deviceId": HA_ID,
                                                      "commands": [{"name": "X", "raw": "HA:light.living:toggle"}]})
        check(st == 400 and r.get("count") == 0, "an import into the Home Assistant device: 400", str((st, r)))
        st, r = hub.http_post("/api/commands-batch", {"deviceId": "1",
                                                      "commands": [{"name": "Y", "raw": "HA:light.living:toggle"}]})
        check(st == 400, "an HA: code imported into another device: 400", str((st, r)))
        st, r = hub.http_post("/api/command-delete", {"deviceId": HA_ID, "command": "Movie: Run"})
        check(st == 409 and command(device(hub, HA_ID), "Movie: Run"), "an exported command cannot be deleted: 409",
              str((st, r)))
        st, r = hub.http_post("/api/command-delete", {"deviceId": HA_ID, "command": "Old switch: On"})
        check(st == 200 and not command(device(hub, HA_ID), "Old switch: On"),
              "a command whose entity left the export can be deleted", str((st, r)))

        # 6. a combined device with an ha command
        st, r = hub.http_post("/api/command-save", {"deviceId": COMBINED_ID, "name": "Lumini Living: Toggle",
                                                    "transport": "ha", "entityId": "light.living", "action": "toggle"})
        comb = device(hub, COMBINED_ID)
        c = command(comb, "Lumini Living: Toggle")
        check(st == 200 and c and c.get("transport") == "ha" and c.get("entityId") == "light.living" and "keyCode" not in c,
              "a combined device adds an ha command for an exported entity", str((st, r, c)))
        check("ha" in (comb or {}).get("transports", []) and (command(comb, "PowerToggle") or {}).get("transport") == "ir",
              "the device keeps both transports and its IR command", str(comb))
        st, r = hub.http_post("/api/command-save", {"deviceId": COMBINED_ID, "name": "Hall", "transport": "ha",
                                                    "entityId": "light.hall", "action": "toggle"})
        check(st == 400, "an entity that is not exported: 400", str((st, r)))
        st, r = hub.http_post("/api/command-save", {"deviceId": COMBINED_ID, "name": "Blinds open", "transport": "ha",
                                                    "entityId": "cover.blinds", "action": "toggle"})
        check(st == 400, "an action the entity's domain does not have: 400", str((st, r)))
        ha.drain()
        job = post_async(hub, {"deviceId": COMBINED_ID, "command": "Lumini Living: Toggle"})
        ev = answer(ha, 9)
        job["thread"].join()
        check(ev and ev.get("key") == "light.living" and job.get("st") == 200,
              "the combined device's ha command goes to the integration", str((ev, job)))

        st, r = hub.http_post("/api/command-save", {"deviceId": COMBINED_IR_ID, "name": "Bedroom light", "transport": "ha",
                                                    "entityId": "light.living", "action": "turn_on"})
        comb_ir = device(hub, COMBINED_IR_ID)
        check(st == 200 and (comb_ir or {}).get("transports") == ["ir", "ha"]
              and (command(comb_ir, "Bedroom light") or {}).get("entityId") == "light.living",
              "a combined device without ha gets it with its first Home Assistant command", str((st, r, comb_ir)))

        # 7. the managed device
        for body, name in (({"deviceId": HA_ID, "type": "IR"}, "its type cannot change"),
                           ({"deviceId": HA_ID, "type": "Combined", "transports": ["ir", "ha"]}, "it cannot become combined"),
                           ({"deviceId": "1", "type": "HomeAssistant"}, "another device cannot take its type"),
                           ({"name": "Second", "type": "HomeAssistant"}, "a second one cannot be made")):
            st, r = hub.http_post("/api/device-save", body)
            check(st == 400 and "Home Assistant integration" in str(r.get("error")), name + ": 400", str((st, r)))
        check(device(hub, HA_ID).get("type") == "HomeAssistant" and device(hub, "1").get("type") != "HomeAssistant",
              "the types stayed")
        st, r = hub.http_post("/api/device-save", {"deviceId": HA_ID, "name": "Casa", "type": "HomeAssistant"})
        check(st == 200 and device(hub, HA_ID).get("name") == "Casa", "its name can change", str((st, r)))
        st, r = hub.http_get("/api/ha/catalog")
        check(r.get("deviceId") == HA_ID, "the catalog names the device's id", str(r.get("deviceId")))
        try:
            with open(os.path.join(hub.data_dir, "config", "ha_catalog.json")) as f:
                saved_id = json.load(f).get("deviceId")
        except (OSError, ValueError) as e:
            saved_id = str(e)
        check(saved_id == HA_ID, "the device's id is saved with the catalog", str(saved_id))
        st, r = hub.http_post("/api/device-delete", {"deviceId": HA_ID})
        check(st == 409 and device(hub, HA_ID) is not None, "a device an activity uses is not deleted (409)", str((st, r)))
        hub.http_post("/api/activity-delete", {"id": "90"})
        st, r = hub.http_post("/api/device-delete", {"deviceId": HA_ID})
        check(st == 200 and device(hub, HA_ID) is None, "unused, the device can be deleted", str((st, r)))
        ha.send_json({"action": "ha_catalog", "msgId": 20, "entities": ENTITIES})
        ack_for(ha, 20)
        time.sleep(0.3)
        st, r = hub.http_get("/api/devices")
        has = [d for d in (r.get("devices") if isinstance(r, dict) else r) if d.get("type") == "HomeAssistant"]
        check(len(has) == 1 and str(has[0].get("id")) == HA_ID and len(has[0].get("commands", [])) == 9,
              "the next catalog brings it back with the same id, once", str([(d.get("id"), len(d.get("commands", []))) for d in has]))
        ha.send_json({"action": "ha_catalog", "msgId": 21, "entities": ENTITIES})
        ack_for(ha, 21)
        time.sleep(0.3)
        st, r = hub.http_get("/api/devices")
        check(len([d for d in (r.get("devices") if isinstance(r, dict) else r) if d.get("type") == "HomeAssistant"]) == 1,
              "never a second one")

        # the integration gone; a smaller catalog marks the combined device's command too
        ha.close()
        time.sleep(0.3)
        t0 = time.time()
        st, r = hub.http_post("/api/ir-send", {"deviceId": COMBINED_ID, "command": "Lumini Living: Toggle"})
        check(st == 503 and r.get("error") == "Home Assistant not connected" and time.time() - t0 < 1.0,
              "integration gone: 503 at once", str((st, r)))
        st, r = hub.http_get("/api/ha/catalog")
        check(r.get("connected") is False and r.get("count") == 3, "catalog kept, not connected", str(r))
        ha2 = hub.ws()
        ha2.wait_for("snapshot", 5)
        ha2.send_json({"action": "ha_catalog", "msgId": 10, "entities": ENTITIES[1:]})
        a = ack_for(ha2, 10)
        time.sleep(0.3)
        dev, comb = device(hub, HA_ID), device(hub, COMBINED_ID)
        check(a and a.get("ok") and (command(dev, "Living lights: Toggle") or {}).get("unavailable") is True
              and (command(comb, "Lumini Living: Toggle") or {}).get("unavailable") is True
              and len((dev or {}).get("commands", [])) == 9,
              "an entity left the export: its commands stay, unavailable, on both devices", str(a))
        ha2.close()

    print("[%s] test_ha_entities_api: %d failure(s)" % ("+" if failed == 0 else "-", failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
