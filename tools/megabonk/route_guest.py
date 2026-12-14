# SPDX-License-Identifier: MIT
"""Run inside DroidDeck. Return selected facts only, never raw arguments, paths or logs."""
import json
import os
from pathlib import Path
import re
import stat


def active_log(proc, names):
    # Read a regular file held open by this process, without moving its offset.
    logs = {}
    for fd in (proc / "fd").iterdir():
        try:
            path = os.readlink(fd)
            if Path(path).name.lower() not in names:
                continue
            st = fd.stat()
            if not stat.S_ISREG(st.st_mode):
                continue
            with fd.open("rb") as stream:
                if not os.path.samestat(st, os.fstat(stream.fileno())) or os.readlink(fd) != path:
                    continue
                logs[st.st_dev, st.st_ino] = stream.read(1024 * 1024).decode("utf8", "replace")
        except OSError:
            continue
    return next(iter(logs.values())) if len(logs) == 1 else ""


def graphics(log):
    # Unity's selected device block. A Vulkan loader probe or "zink Vulkan"
    # inside the renderer string does not identify Unity's graphics API.
    versions = re.findall(r"(?im)^[ \t]*Version:[ \t]*([^\r\n]+)", log)
    renderers = re.findall(r"(?im)^[ \t]*Renderer:[ \t]*([^\r\n]+)", log)
    api = "unknown"
    if len(versions) == 1:
        version = versions[0].strip().lower()
        if version.startswith("vulkan"):
            api = "vulkan"
        elif version.startswith("direct3d 11"):
            api = "d3d11"
        elif re.match(r"(?:opengl(?: core)? |[1-4]\.\d.*(?:core profile|mesa))", version):
            api = "opengl"
    renderer = renderers[0].lower() if len(renderers) == 1 else ""
    return dict(api=api, ours=bool(re.search(r"\bmali-g\d+[^\n]*\(mali-own\)", renderer)),
                zink="zink" in renderer, fallback=bool(re.search(
                    r"llvmpipe|swiftshader|softpipe|swrast|panvk|droidbridge|fake backend", renderer)),
                unsupportedShaderLines=sum(bool(re.search(r"(?i)shader.*(?:unsupported|not supported)", line))
                                           for line in log.splitlines()))


def start(proc):
    return int((proc / "stat").read_text().rsplit(")", 1)[1].split()[19])


def sample(proc):
    args = (proc / "cmdline").read_bytes().decode("utf8", "replace").lower().split("\0")
    names = {arg.replace("\\", "/").rsplit("/", 1)[-1] for arg in args}
    linux, windows = "megabonk.x86_64" in names, "megabonk.exe" in names
    if linux == windows:
        return
    tick = start(proc)
    maps = (proc / "maps").read_text(errors="replace").lower()
    if ("/unityplayer.so" if linux else "/unityplayer.dll") not in maps:
        return
    env = dict(item.split("=", 1) for item in (proc / "environ").read_bytes().decode(
        "utf8", "replace").split("\0") if "=" in item)
    if env.get("SteamAppId") != "3405340":
        return
    log = active_log(proc, {"player.log"})
    dx = active_log(proc, {"megabonk_d3d11.log"}) if windows else ""
    if windows and not dx:
        dx = active_log(proc, {"megabonk_dxgi.log"})
    if tick != start(proc):
        return
    return dict(pid=int(proc.name), start=tick, linux=linux,
                fex=bool(re.search(r"/(?:fex|fexinterpreter)(?:\s|$)|/libfexcore\.so", maps)) or
                    Path(os.readlink(proc / "exe")).name.lower() in {"fex", "fexinterpreter"},
                forceVulkan="-force-vulkan" in args,
                otherForce=any(a.startswith(("-force-gl", "-force-d3d", "-force-gles")) for a in args),
                wine="/wined3d.dll" in maps, dxvk=bool(re.search(r"(?im)^\s*info:\s+DXVK: v\d", dx)),
                icd=bool(re.search(r"/libvulkan_mali\.so(?:[.\s]|$)", maps)),
                conflicting=bool(re.search(r"/libvulkan_(?:droidbridge|lvp|panfrost|panvk)\.so", maps)),
                forced=any(k.startswith("MALI_ADVERTISE_") and v not in ("", "0") for k, v in env.items()),
                logOpen=bool(log), **graphics(log))


def collect(root):
    games = []
    for proc in root.iterdir():
        if proc.name.isdigit():
            try:
                entry = sample(proc)
            except (OSError, ValueError, IndexError):
                continue
            if entry:
                games.append(entry)
    return games


if __name__ == "__main__":
    print(json.dumps(collect(Path("/proc"))))
