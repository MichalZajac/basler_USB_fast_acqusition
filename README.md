# Basler USB fast display pipeline

This project is a low-latency multi-camera grab/display path for Ubuntu with Basler USB cameras and pylon.

Design choices:

- one grab thread per camera
- `GrabStrategy_LatestImageOnly` so display lag never backs up acquisition
- three-slot latest-frame buffer between grab and display
- prefer sensor-native low-bandwidth formats such as `Bayer*8` or `Mono8` on the camera side
- direct pass-through for `BGR8`, `RGB8`, or `Mono8` when that is already the active camera format
- pylon conversion to packed `BGR8` only when the incoming format needs host-side conversion for display
- one in-process GStreamer pipeline per camera window on Linux
- topology-aware USB controller budgeting for shared-controller setups
- optional explicit per-camera or total `DeviceLinkThroughputLimit` caps

It defaults to the first two detected cameras.

## Build

```bash
cd /home/mts/DEV/Basler_USB_Cameras/FastestePipelineTests
make
```

## Run

```bash
./basler_dual_display
```

Useful options:

```bash
./basler_dual_display --count 3
./basler_dual_display --count 3 --target-fps 30
./basler_dual_display --count 3 --target-fps 60
./basler_dual_display --sink xvimagesink,ximagesink,autovideosink
./basler_dual_display --serial 12345678 --serial 87654321
./basler_dual_display --duration 10
./basler_dual_display --pixel-format Mono8
./basler_dual_display --max-buffers 16
./basler_dual_display --throughput-limit 150000000
./basler_dual_display --throughput-budget 300000000
./basler_dual_display --usb-controller-budget 360000000
./basler_dual_display --max-transfer-size 1048576 --num-urbs 32
```

Recommended for stable multi-camera:

- 2 cameras: `./basler_dual_display --count 2` (defaults are fine)
- 3 cameras on this rig: `./basler_dual_display --count 3`
- For a fixed rate across all cameras: `./basler_dual_display --count 3 --target-fps 60`
- For maximum FPS on a stronger shared controller, raise `--usb-controller-budget` in small steps and watch `max_host_gap_ms` / `max_cam_gap_ms`.

Notes:

- Default sink order is `xvimagesink`, `ximagesink`, `autovideosink`.
- The display path binds to the installed GStreamer runtime libraries dynamically, so no GStreamer development package is needed just to build this app.
- At startup the app maps selected camera serials to `/sys/bus/usb/devices`, prints each USB bus/controller, and counts how many selected cameras share each xHCI controller.
- If multiple selected cameras share one USB3 controller and `--target-fps` is not set, the app enables `AcquisitionFrameRate` for those cameras and splits `--usb-controller-budget` across them. The default shared-controller budget is 320 MB/s.
- Cameras that are alone on their USB3 controller run uncapped by default.
- The app does not automatically apply `DeviceLinkThroughputLimit` anymore. The previous default could pause camera-side acquisition when the camera transmit FIFO filled. Use `--throughput-limit` or `--throughput-budget` only when you explicitly want Basler link throttling.
- For multi-camera, `MaxNumBuffer` is auto-bumped to 16. For `--count >= 3`, `MaxTransferSize=262144` and `NumMaxQueuedUrbs` is sized from `/sys/module/usbcore/parameters/usbfs_memory_mb` so the default kernel USBFS memory is not overcommitted.
- Camera auto-loops (`ExposureAuto`, `GainAuto`, `BalanceWhiteAuto`) are disabled to keep frame cadence steady.
- `--target-fps` enables `AcquisitionFrameRateEnable` and caps each camera's `AcquisitionFrameRate`.
- Each per-second log line includes `max_host_gap_ms` (longest interval between successful retrieves on the host) and `max_cam_gap_ms` (longest interval between camera-side timestamps). When the two match, the camera itself paused acquisition. When `max_host_gap_ms >> max_cam_gap_ms`, the camera produced frames on time but USB delivery was late.
- Each startup prints diagnostics per camera: `ResultingFrameRate`, `ExposureTime`, `PayloadSize`, current `DeviceLinkCurrentThroughput`, and host bandwidth estimate, so you can size `--target-fps` and `--throughput-budget` precisely.
- `glimagesink` can still be forced explicitly on desktops where the GL stack is known-good.
- `autovideosink` is the compatibility fallback.

### Diagnosing 3-camera stalls on this hardware

On this machine, `lsusb -t` shows both `daA1440-220uc` cameras on Bus 004, controller `0000:80:14.0`, while the `a2A2464-77ucPRO` is on Bus 010, controller `0000:87:00.0`. The two daA cameras therefore share one 5 Gbit/s USB3 controller; the a2A camera has a separate controller.

The old `--count 3` default applied `DeviceLinkThroughputLimit=150000000` to every camera. In a short acquisition test, the a2A camera dropped from 30 FPS to 11-24 FPS even with `fakesink`, and its `max_host_gap_ms` matched `max_cam_gap_ms` at 199-635 ms. Matching gaps mean the camera paused acquisition; the display path was not the bottleneck.

With the topology-aware default, the a2A camera runs uncapped on its own controller, and the two daA cameras are capped by `AcquisitionFrameRate(auto_usb)` to about 103 FPS each from the default 320 MB/s shared-controller budget. A 10-second `fakesink` run held:

- a2A2464-77ucPRO: 77-78 FPS, `max_host_gap_ms` 13, `max_cam_gap_ms` 12
- daA1440-220uc 41904841: 102-103 FPS, `max_host_gap_ms` 9-10, `max_cam_gap_ms` 9
- daA1440-220uc 41904842: 102-103 FPS, `max_host_gap_ms` 9-10, `max_cam_gap_ms` 9

If you move cameras between ports, check the printed `controller=` lines. If all cameras are on separate controllers, they will run uncapped unless you set `--target-fps`. If three cameras share one controller, the same budget is split three ways.
