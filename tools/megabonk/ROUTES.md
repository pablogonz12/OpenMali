# Check the renderer used by a running Megabonk session

This is an opt-in companion to run.sh. It leaves Steam launch options, the selected depot, saves, device settings, driver selection and the running game alone. It never sets MALI_ADVERTISE flags. The default command is an offline preview.

```sh
python3 -I -B tools/megabonk/route_probe.py linux-vulkan
python3 -I -B tools/megabonk/test_route_probe.py
```

On an enabled farm device under your control, use an existing OpenMali session. Wait until the game has focus and reach the same Fox scene before each sample. Keep the resolution, build, power mode and refresh rate fixed. Use the actual farm alias and the corresponding explicit transport. DROIDDECKCTL and DROIDDECK_PACKAGE can select the local launcher.

```sh
python3 -I -B tools/megabonk/route_probe.py linux-vulkan --alias x8 --serial "$ANDROID_SERIAL" --seconds 30 --capture
```

The capture uses droiddeckctl pacing, which clears, enables and then disables Android SurfaceFlinger timestats. Do not overlap another recording. No account data, raw launch options, log text or serial is included in the report.

| Argument | Session to observe | Required evidence |
| --- | --- | --- |
| linux-default | Steam Properties > Compatibility > Linux x86 (FEX), no Unity API override | Megabonk.x86_64, FEX and OpenGL or Vulkan |
| linux-vulkan | Same Linux build, Unity launch option `-force-vulkan` | Same process checks plus Vulkan selected in the live Unity log |
| wined3d | Windows DX11 build using WineD3D | Megabonk.exe, WineD3D mapped, D3D11 and Zink |
| dxvk | Windows DX11 build only if real features permit | D3D11 and an active DXVK log with a version line |

Selecting [Linux x86 (FEX)](https://github.com/Droid-Deck/DroidDeck/issues/464) in Steam may download a [different game build](https://steamdb.info/depot/3405341/). This tool does not make that change. Linux removes the Wine/D3D hop but still translates x86 instructions. An OpenGL build using Zink can mention Vulkan in the renderer string. The probe checks the Unity version line independently.

Both samples require the focused app, a stable process, readable mapped libraries, an open Player.log, Mali-G series mali-own renderer and matching ICD. Missing information, incompatible switches, observed fallback, battery temperature at or above 38 C, or a mixed layer name or refresh rate produce exit 3 without reporting a rate. Some builds may hide FEX, close the log, rotate it, or format device details differently. These are inconclusive runs. The shader count covers matching lines in the first MiB of the open log.

Record three interleaved runs per route after warm-up, along with build IDs, resolution, scene and separate matched screenshots. Compare Fox colors before interpreting speed. Endpoint checks cannot detect a focus switch that reverses within the window. Multiple surfaces with the same normalized name can be aggregated by the collector. The rate measures layer updates only. A 120 Hz display, an 8 ms histogram bin or 120 layer updates per second cannot establish 120 unique game frames.
