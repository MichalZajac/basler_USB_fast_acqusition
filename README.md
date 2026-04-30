# Basler USB fast display pipeline

This project is a low-latency dual-camera grab/display path for Ubuntu with Basler USB cameras and pylon.

Design choices:

- one grab thread per camera
- `GrabStrategy_LatestImageOnly` so display lag never backs up acquisition
- three-slot latest-frame buffer between grab and display
- prefer sensor-native low-bandwidth formats such as `Bayer*8` or `Mono8` on the camera side
- direct pass-through for `BGR8`, `RGB8`, or `Mono8` when that is already the active camera format
- pylon conversion to packed `BGR8` only when the incoming format needs host-side conversion for display
- one in-process GStreamer pipeline per camera window on Linux
- optional per-camera or total USB throughput caps for shared-controller setups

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
./basler_dual_display --sink xvimagesink
./basler_dual_display --sink ximagesink
./basler_dual_display --sink xvimagesink,ximagesink,autovideosink
./basler_dual_display --serial 12345678 --serial 87654321
./basler_dual_display --duration 10
./basler_dual_display --pixel-format Mono8
./basler_dual_display --max-buffers 4
./basler_dual_display --throughput-limit 150000000
./basler_dual_display --throughput-budget 300000000
./basler_dual_display --max-transfer-size 1048576 --num-urbs 32
```

Notes:

- The default sink order is `xvimagesink`, `ximagesink`, `autovideosink`.
- The display path binds to the installed GStreamer runtime libraries dynamically, so no GStreamer development package is needed just to build this app.
- `glimagesink` can still be forced explicitly on desktops where the GL stack is known-good.
- By default, the app disables `DeviceLinkThroughputLimitMode` so each camera can run at its configured speed. Use `--throughput-limit` for an explicit per-camera cap, or `--throughput-budget` to split a total budget across all selected cameras.
- `autovideosink` is the compatibility fallback.
- If both cameras are on the same USB controller and you run near bus limits, image rate is still bounded by USB bandwidth and exposure time. This app removes queueing latency on the host side; it does not change the bus ceiling.
