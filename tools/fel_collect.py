"""On-device collection for fel_playback.py. Requires an idle Kodi and local MKVs."""

import socket, json, time, os, re
import tempfile, subprocess, shutil
from fel_playback import (
    CAPTURE_VERSION,
    GROUPS,
    DURATION,
    check_window,
    expected,
    ready,
    require,
    steady_start,
)


def rpc(method, params=None, timeout=12):
    i = time.monotonic_ns() % 1000000
    with socket.create_connection(("127.0.0.1", 9090), timeout) as c:
        req = dict(jsonrpc="2.0", id=i, method=method)
        if params is not None:
            req["params"] = params
        c.sendall(json.dumps(req).encode())
        buf = ""
        while True:
            data = c.recv(65536)
            if not data:
                raise RuntimeError("RPC disconnected")
            buf += data.decode("utf-8", "replace")
            while buf.strip():
                buf = buf.lstrip()
                try:
                    r, n = json.JSONDecoder().raw_decode(buf)
                except ValueError:
                    break
                buf = buf[n:]
                if r.get("id") == i:
                    if "error" in r:
                        raise RuntimeError(str(r["error"])[:140])
                    return r["result"]


def read(p):
    try:
        return open(p).read().strip()
    except OSError:
        return ""


now = time.monotonic


def emit(event, **kw):
    print(json.dumps(dict(event=event, at=time.strftime("%H:%M:%S"), **kw)), flush=True)


def active():
    return rpc("Player.GetActivePlayers")


def item():
    return rpc("Player.GetItem", {"playerid": 1, "properties": ["file"]})["item"][
        "file"
    ]


def stamp():
    t = rpc(
        "Player.GetProperties",
        {
            "playerid": 1,
            "properties": [
                "time",
                "speed",
                "cachepercentage",
                "audiostreams",
                "currentaudiostream",
            ],
        },
    )
    p = t["time"]
    return (
        round(
            p["hours"] * 3600
            + p["minutes"] * 60
            + p["seconds"]
            + p["milliseconds"] / 1000,
            3,
        ),
        t["speed"],
        (t["currentaudiostream"] or {}).get("codec", ""),
    )


def num(v):
    try:
        return int(v, 0)
    except:
        return -1


def hw():
    video = "/sys/class/video/"
    sink = "/sys/module/amvideo/parameters/"
    hdmi = "/sys/class/amhdmitx/amhdmitx0/"
    route = list(map(int, read(video + "presentation_route_state").split()))
    if len(route) == 5 and not route[3]:
        time.sleep(0.015)
        route = list(map(int, read(video + "presentation_route_state").split()))
    fps = dict(
        (k, num(v))
        for k, v in re.findall(
            r"(\w+):(0x[0-9a-fA-F]+|[0-9]+)", read(video + "fps_info")
        )
    )
    return dict(
        mode=read("/sys/class/display/mode"),
        frac=num(read(hdmi + "frac_rate_policy")),
        hdr=read(hdmi + "hdmi_hdr_status"),
        hpd=num(read(hdmi + "hpd_state")),
        enabled=num(read(video + "video_layer1_state")),
        off=num(read(video + "disable_video")),
        hold=num(read(video + "hold_video")),
        route=route,
        pts=num(read("/sys/class/tsync/pts_video")),
        frames=fps.get("frames", -1),
        epoch=fps.get("epoch", -1),
        display=num(read(sink + "display_frame_count")),
        drops=num(read(sink + "drop_frame_count")),
        w=num(read(video + "frame_width")),
        h=num(read(video + "frame_height")),
    )


def isgui(h):
    return (
        h["mode"] == "2160p60hz"
        and h["frac"] == 0
        and h["hdr"] == "SDR"
        and h["hpd"] == 1
    )


def gui():
    start = now()
    stable = None
    while now() - start < 30:
        h = hw()
        if not active() and isgui(h):
            if stable and now() - stable >= 1.8:
                emit("gui", elapsed=round(now() - start, 2), hw=h)
                return h
            stable = stable or now()
        else:
            stable = None
        time.sleep(0.25)
    raise RuntimeError("GUI did not settle " + str(h))


def stop():
    for _ in range(5):
        if not active():
            return
        if not item().startswith(root + "/"):
            raise RuntimeError("foreign playback")
        rpc("Player.Stop", {"playerid": 1})
        time.sleep(0.45)
    if active():
        raise RuntimeError("stop timed out")


def observe(label, kind, path, before, target=None):
    started = now()
    emit("request", name=label, kind=kind, target=target)
    if target is None:
        rpc(
            "Player.Open",
            {"item": {"file": path}, "options": {"resume": False}},
            timeout=35,
        )
    else:
        if item() != path:
            raise RuntimeError("Unexpected item before seek")
        rpc(
            "Player.Seek",
            {
                "playerid": 1,
                "value": {
                    "time": {
                        "hours": target // 3600,
                        "minutes": (target // 60) % 60,
                        "seconds": target % 60,
                        "milliseconds": 0,
                    }
                },
            },
            timeout=30,
        )
    arrival = None
    samples = []
    startup_resets = 0
    while now() - started < 32:
        time.sleep(0.36)
        h = hw()
        if not active() or item() != path:
            require(len(samples) < 2, label + " playback lost")
            startup_resets += bool(samples)
            samples.clear()
            continue
        t, s, a = stamp()
        elapsed = now() - started
        if arrival is None and (target is None or abs(t - target) < 4):
            arrival = elapsed
        if arrival is None:
            continue
        if (
            not ready(label, h)
            or s != 1
            or not a
            or (target is None and h["epoch"] == before["epoch"])
        ):
            require(len(samples) < 2, label + " signal lost")
            startup_resets += bool(samples)
            samples.clear()
            continue
        sample = dict(hw=h, t=t, s=s, audio=a, elapsed=elapsed)
        # Allow display startup until both consumption and video time advance.
        if len(samples) == 1 and (
            h["frames"] == samples[0]["hw"]["frames"]
            or h["pts"] == samples[0]["hw"]["pts"]
        ):
            startup_resets += 1
            samples.clear()
        samples.append(sample)
        steady = steady_start(samples, kind)
        if steady and elapsed - steady["elapsed"] >= DURATION[kind]:
            row = dict(
                name=label,
                kind=kind,
                target=target,
                arrival=arrival,
                first=samples[0],
                last=sample,
                samples=samples,
                startup_resets=startup_resets,
                stalls=0,
            )
            try:
                metrics = check_window(row)
            except ValueError as error:
                emit("failed", reason=str(error), **row)
                raise
            emit("pass", **metrics, **row)
            return
    raise RuntimeError(label + " playback timed out")


def meta():
    require(re.fullmatch("/tmp/fel-[a-zA-Z0-9_-]+", root), "invalid alias directory")
    sql = (
        """SELECT f.strFilename,COALESCE(s.strVideoCodec,''),COALESCE(s.strHdrType,''),COALESCE(s.strHdrTypeAlt,''),COALESCE(s.strDvProfile,'')
        FROM files f JOIN path p USING (idPath) JOIN streamdetails s ON s.idFile=f.idFile AND s.iStreamType=0
        WHERE p.strPath GLOB '%s/*' ORDER BY f.strFilename"""
        % root
    )
    r = subprocess.check_output(
        [
            "sqlite3",
            "-readonly",
            "-cmd",
            ".timeout 2500",
            "/storage/.kodi/userdata/Database/MyVideos131.db",
            sql,
        ],
        timeout=5,
        text=True,
    )
    data = {}
    for line in r.splitlines():
        key, *cols = line.split("|")
        data.setdefault(key[:-4], []).append(cols)
    return data


def groupmeta(names):
    db = meta()
    return {k: db[k] for k in names if k in db}


def checkstop(names, seen):
    last = groupmeta(names)
    emit("prestop", names=names, rows=last, playing=item().startswith(root + "/"))
    require(last == expected(seen.intersection(names)), "unexpected pre-stop metadata")
    start = now()
    stop()
    stopped = now()
    emit("stopped", after=round(stopped - start, 3))
    while True:
        rows = groupmeta(names)
        if rows != last:
            emit(
                "updated",
                elapsed=round(now() - stopped, 3),
                rows={k: v for k, v in rows.items() if last.get(k) != v},
            )
            last = rows
        if rows == expected(names) or now() - stopped > max(12, 4 * len(names)):
            emit(
                "metadata",
                ok=rows == expected(names),
                names=names,
                rows=rows,
                elapsed=round(now() - stopped, 3),
            )
            require(rows == expected(names), "missing post-stop metadata")
            return
        time.sleep(0.28)


def run(paths):
    global root
    groups = GROUPS
    require(not active(), "player busy")
    for key in "MQGSHVB":
        require(
            os.path.isabs(paths[key]) and os.path.isfile(paths[key]),
            key + " missing media",
        )
    root = tempfile.mkdtemp(prefix="fel-", dir="/tmp")
    try:
        # Prepare directories before Kodi may cache them.
        for group in groups:
            for name, seeks in group:
                sub = root + "/" + name
                if not os.path.exists(sub):
                    os.mkdir(sub)
                    os.symlink(paths[name[0]], sub + "/" + name + ".mkv")
        require(not meta(), "alias already cached")
        emit(
            "start",
            version=CAPTURE_VERSION,
            root=root,
            hw=hw(),
            logpos=os.stat("/storage/.kodi/temp/kodi.log").st_size,
        )
        seen = set()
        for group in groups:
            gui()
            for index, (name, seeks) in enumerate(group):
                p = root + "/" + name + "/" + name + ".mkv"
                if index and (not active() or not item().startswith(root + "/")):
                    raise RuntimeError("lost prior playback")
                if not index and active():
                    raise RuntimeError("foreign playback before start")
                observe(name, "switch" if index else "open", p, hw())
                for target in seeks:
                    observe(name, "seek", p, hw(), target)
            names = [name for name, seeks in group]
            checkstop(names, seen)
            seen.update(names)
        gui()
        names = set(name for g in groups for name, _ in g)
        rows = meta()
        emit("allmetadata", ok=rows == expected(names), count=len(rows), rows=rows)
        emit("done", logpos=os.stat("/storage/.kodi/temp/kodi.log").st_size)
    finally:
        try:
            if active() and item().startswith(root + "/"):
                stop()
        finally:
            shutil.rmtree(root)
