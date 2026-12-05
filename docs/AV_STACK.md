---
title: AV Stack
layout: default
description: "The ROS 2 mission layer: ROS 2 Humble + Isaac ROS + Nav2 install, cuVSLAM visual SLAM, nvblox 3D occupancy, the Metis detect node, and the systemd mission graph on the Jetson Orin NX 16GB."
nav_order: 25
---

# AV Application Stack: ROS 2 + Isaac ROS + cuVSLAM + nvblox + Nav2

## Purpose

This page is the reference for the whole ROS 2 / mission layer (Layer 2): the Phase 5 install (ROS 2 Humble + Isaac ROS + Nav2 + MAVROS), the systemd mission graph and its config, the Metis detect node, DDS tuning, and per-subsystem health checks. The layer is optional: the baseline image (Phases 1 to 4) boots and runs without it. Install Phase 5 once you have the ZED X driver source and want the full vision and planning pipeline. Phase 5 is installed and verified live on the reference device (2026-06-11): OpenCV-CUDA, ROS 2 + Isaac ROS + Nav2 + MAVROS, the mission service, and Metis inference at 49.2 FPS (see § Voyager inference below).

The pipeline runs: camera, then object detection (Metis NPU) and depth (GPU) and visual SLAM (cuVSLAM), then occupancy (nvblox), then planning (Nav2). The `jetson-av-mission.service` unit orchestrates it. **First live run 2026-06-11**: camera (zed-ros2-wrapper v5.3.1 at /opt/zed_ros_ws), detect (`/opt/jetson-av/detect_metis.py` → `/detections`), cuVSLAM (initialized on GPU via `/opt/jetson-av/zedx_vslam.launch.py` remappings), and Nav2 all active under systemd; mavros idles until a flight controller is attached; the nvblox example launch is an open item.

The baseline this layer builds on is verified live on the reference device (2026-06-10): the PREEMPT_RT kernel is active (`/sys/kernel/realtime` reads `1`), the Metis NPU enumerates on PCIe at `0004:01:00.0` and binds to the `metis` driver, the NVMe root is mounted at `/`, and the board runs in MAXN_SUPER mode with 8 cores online. The ZED X capture path is verified live end-to-end (2026-06-11): pyzed opens the camera (HD1200@30) and captures 29.5 FPS stereo with CUDA depth maps. See [Drivers]({{ '/DRIVERS' | relative_url }}#15-verification-on-target) §1.5 for the SPSC/daemon pieces this requires. CUDA userspace (nvidia-jetpack) is installed and verified (14/14 `verify_opengl_cuda.sh` checks).

{: .important }
Anything on this page that touches the Metis (the detect node, Voyager inference, the C++ samples) needs a sane system clock: `date` must read 2020 or later. The battery-less carrier cold-boots at 1970, and a 1970 clock leaves the NPU dead with `axl IRQ MSI timeout` in dmesg. Current images guard against this automatically; see [Operations]({{ '/OPERATIONS' | relative_url }}#0-the-golden-rule-the-clock-must-be-sane--2020) and [Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg) H-13.

## Components

| Layer | Component | Compute | Pinned to |
|---|---|---|---|
| Camera | ZED X via `zed_wrapper` | ISP + NVMM buffers | cores 2-3 |
| Object detection | `detect_metis.py` (Voyager `axelera.app` inference stream) | Metis NPU | core 1 |
| Depth | ZED SDK stereo | GPU (CUDA) | cores 2-3 (shared with camera) |
| Visual SLAM | `isaac_ros_visual_slam` (cuVSLAM) | GPU + CPU | cores 4-5 |
| 3D mapping | `isaac_ros_nvblox` | GPU | core 6 (shared with Nav2; the wrapper needs two cores) |
| Planning | `nav2_bringup` (Hybrid A* + DWB) | CPU | core 6 |
| FCU bridge | `mavros` | CPU | core 7 |
| Black-box | `jetson-blackbox.service` | CPU | unpinned (housekeeping cores 0, 6, 7) |
| Brownout guard | `jetson-brownout-guard.service` | CPU (low) | unpinned (housekeeping cores 0, 6, 7) |

CPU pinning is enforced in [launch_av_mission.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/launch_av_mission.sh): each node spawns as a transient unit, `systemd-run --unit=jetson-av-<label> --slice=jetson-av.slice --property="AllowedCPUs=<cores>"` (plus `CPUQuota=400%` and `Restart=always`). Cores 1 to 5 are the kernel's isolated set (see [Kernel options]({{ '/KERNEL_OPTIMIZATIONS' | relative_url }}#1-real-time-core-foundational), section 1). Services without explicit pinning, such as the black-box recorder and brownout guard, run on the non-isolated housekeeping cores 0, 6, and 7.

## Installation

[install_av_phase5.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_av_phase5.sh) is the single entry point. The first-boot service runs it when staged at `/home/j/phase5/` and the device has a network. On devices flashed before 2026-06-11 the staged copies carry the lib-sourcing bug ([Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#p-1-phase-5-completes-but-installs-nothing-steprun-command-not-found) P-1). Phase 3 stages everything the installer calls into `/home/j/phase5/`: the step scripts (including `install_zed_ros2_wrapper.sh` and `install_mission_inference.sh`) plus the 3c payloads `detect_metis.py` and `zedx_vslam.launch.py`. Run it from a repo checkout instead:

```bash
cd ~/Documents/jetson-rt-stack && sudo bash scripts/install_av_phase5.sh
```

Each step runs a pre-check and a post-check:

1. Build and install OpenCV-CUDA: see [CUDA Libraries]({{ '/CUDA_LIBS' | relative_url }}). Cached as a `.deb` for reuse.
2. Verify the CUDA/OpenGL stack: runs [verify_opengl_cuda.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/verify_opengl_cuda.sh). This step is warn-only, so a missing piece does not block downstream installs.
3. Install ROS 2 Humble, Isaac ROS, Nav2, and MAVROS: adds the `packages.ros.org` repository AND NVIDIA's Isaac apt repo (`isaac.download.nvidia.com/isaac-ros/release-3 jammy release-3.0`), then installs `ros-humble-ros-base` plus the `ros-humble-` packages `isaac-ros-nitros`, `isaac-ros-image-pipeline`, `isaac-ros-visual-slam`, `isaac-ros-nvblox`, `isaac-ros-detectnet` (`isaac-ros-object-detection` does not exist in 3.x), `navigation2`, `nav2-bringup`, `mavros`, and `mavros-extras`. Note: Isaac ROS 4.x requires ROS 2 Jazzy on Ubuntu 24.04; Humble pairs with the Isaac ROS 3.x line. **Apt coverage confirmed sufficient on 2026-06-11** (FIELD_CONFIRM 3.4), no source build needed.
   - **3b.** Build the ZED ROS 2 wrapper ([install_zed_ros2_wrapper.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_zed_ros2_wrapper.sh)): colcon workspace at `/opt/zed_ros_ws`, the mission camera node.
   - **3c.** Stage mission inference ([install_mission_inference.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_mission_inference.sh)): the detect node at `/opt/jetson-av/detect_metis.py`, the model under `/opt/jetson-av/models/`, the cuVSLAM launch file `/opt/jetson-av/zedx_vslam.launch.py`, and `/etc/jetson-av/zedx_overrides.yaml`.
4. Install `jetson-av-mission.service`: copies `launch_av_mission.sh` to `/usr/local/bin/`, writes `/etc/jetson-av/mission.conf` (if absent; `FCU_URL` and `ENABLE_MAVROS` default from the baked `/etc/jetson-av/fcu.conf`, see [Configuration]({{ '/CONFIGURATION' | relative_url }}) Flight Controller), and registers the systemd unit. The service is enabled but not started: the operator reviews the config first.

After install, `/etc/profile.d/jetson-av-stack.sh` sources `/opt/ros/humble/setup.bash`, the Isaac ROS workspace (if source-built), the ZED wrapper workspace, and the AV Python virtual environment at `/opt/av-env` in every new login shell, and exports `RMW_IMPLEMENTATION` and `AXELERA_FRAMEWORK`. Note: `/opt/av-env` is provisioned by the first-boot service only when the device has internet. An offline first boot defers it; the service re-runs each boot and completes provisioning once a network is available. Until then, `make verify`'s venv-import step fails.

## Mission config

`/etc/jetson-av/mission.conf` toggles each subsystem (`1` enables, `0` disables):

```sh
ENABLE_CAMERA=1
ENABLE_INFERENCE=1
ENABLE_SLAM=1
ENABLE_NVBLOX=1
ENABLE_NAV2=1
ENABLE_MAVROS=1
FCU_URL=/dev/ttyTHS1:921600
DETECT_NETWORK=yolov5s-v7-coco
DETECT_BUILD_ROOT=/opt/jetson-av/models
DETECT_DEBUG_IMAGE=0
```

`ENABLE_MAVROS` and `FCU_URL` drive the flight-controller bridge (MAVROS is installed by Phase 5). `/dev/ttyTHS0` is the debug console; never point `FCU_URL` at it. The launcher skips a component only when its package is missing; with MAVROS installed but no flight controller attached, `jetson-av-mavros` simply idles and restarts, so set `ENABLE_MAVROS=0` if you want it out of the graph. The `DETECT_*` keys configure the detect node (see [Models](#models)).

Useful patterns:

- Bench testing: `ENABLE_NAV2=0` runs the vision and inference pipeline only, with no planning output.
- Camera-only smoke test: `ENABLE_INFERENCE=0 ENABLE_SLAM=0 ENABLE_NVBLOX=0` confirms whether the camera publishes at all.
- Headless rehearsal: `ENABLE_CAMERA=0` lets you replay a bag into the rest of the pipeline. Modify `launch_av_mission.sh` to spawn a `ros2 bag play` node in place of the camera.

## Running the mission

```bash
# Dry run: log what would launch, without launching it. Output goes to the
# per-launch log, not the terminal:
sudo /usr/local/bin/launch_av_mission.sh --dry-run
sudo cat "$(ls -t /var/log/jetson-av/mission-*.log | head -1)"

# Real launch:
sudo systemctl start jetson-av-mission.service

# Status:
systemctl status 'jetson-av-*'

# Logs:
journalctl -u jetson-av-mission.service -f

# Stop (the slice holds every spawned node unit):
sudo systemctl stop jetson-av.slice
sudo systemctl stop jetson-av-mission.service
```

`launch_av_mission.sh` redirects all of its output to a per-launch log, `/var/log/jetson-av/mission-<timestamp>.log`, so you can diff successive launches. ROS logs from the spawned nodes go to `/var/log/jetson-av/ros/`. `--debug` passes `--log-level debug` to the `ros2 launch` nodes.

Copy-paste commands for the live full-graph run, with the verified 2026-06-11 results (camera, detect, cuVSLAM, and Nav2 active; standalone detect at 8-11 Hz), are in [Samples & Tests]({{ '/SAMPLES' | relative_url }}#4-full-mission-graph-camera--detect--slam--nav2) §4.

## Voyager inference: verified procedure (2026-06-11)

Live-verified on the reference device: **YOLOv5s-v7-coco at 49.2 FPS
end-to-end** on a 1080p video (13.7% CPU: the Metis does the work) and up to
**53.3 FPS on the live ZED X feed** via
[`scripts/demo_zedx_metis.py`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/demo_zedx_metis.py): measured
29.6 FPS at HD1200@30 (camera-limited), 37.3 at HD1200@60 (python copy chain),
53.3 at SVGA@120. A pure C++ port
([`examples/zedx_metis_cpp/`](https://github.com/silicondoritos/jetson-rt-stack/tree/main/examples/zedx_metis_cpp/)) that talks to
`libaxruntime` directly (no app framework, host-side decode+NMS) reaches
**56.4 FPS at HD1200@60 and 74.7 at SVGA@120** headless with yolov5s, and
**57.4 / 95.7 FPS** with yolov8s (`--model yolov8s-coco`, anchor-free DFL
decode), at ~25% GPU, all of it ZED rectification. Full commands +
baselines: [Samples & Tests]({{ '/SAMPLES' | relative_url }}); the C++
architecture, the sensor-fusion sample (depth + skeletons + IMU,
`--depth-every` cadence, NVENC `--record`), and the flag reference:
[ZED X + Metis C++]({{ '/ZEDX_METIS_CPP' | relative_url }}); the
reproducible measured dataset:
[Benchmarks]({{ '/BENCHMARKS' | relative_url }}). What it took, beyond the
Voyager pip wheels:

1. **App-framework deps**: `axelera.app` lives in the voyager-sdk checkout,
   not the wheels. Install `requirements.application.txt` into `/opt/av-env`
   **minus `opencv-python`** (it shadows the CUDA cv2 build,
   [Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#p-6-cv2-import-dies-with-numpycoremultiarray-failed-to-import) P-6) **and `pyopencl`** (no OpenCL
   runtime on Jetson; harmless warning). System deps:
   `libgirepository1.0-dev libcairo2-dev gobject-introspection
   gir1.2-gstreamer-1.0 gir1.2-gst-plugins-base-1.0 gstreamer1.0-tools
   gstreamer1.0-plugins-good gstreamer1.0-plugins-bad`.
2. **GStreamer operators** are a source build: `make operators` in the
   voyager-sdk checkout with `AXELERA_RUNTIME_DIR` pointing at the venv's
   `site-packages/axelera`. Extra apt deps found by trial on L4T R36.4.3:
   `ninja-build opencl-headers ocl-icd-opencl-dev libsimde-dev`.
3. **Decode workaround**: file/RTSP sources fail with `not-negotiated`:
   NVIDIA's `nvv4l2decoder` outputs NVMM-memory caps the Axelera elements
   can't consume. Run with `GST_PLUGIN_FEATURE_RANK=nvv4l2decoder:NONE` to
   force software decode. (Camera-generator sources, like the ZED X demo,
   are unaffected.)
4. **First run compiles the model** (~17 min for yolov5s, cached under the
   voyager checkout). The app API (`create_inference_stream`) defaults to
   `aipu_cores=1`, which is a *different* artifact than `inference.py`'s
   4-core default. Pass `aipu_cores=4` or you trigger a full recompile.

```bash
cd ~/voyager-sdk
# sample video
GST_PLUGIN_FEATURE_RANK=nvv4l2decoder:NONE PYTHONPATH=$PWD DISPLAY=:0 \
  /opt/av-env/bin/python inference.py yolov5s-v7-coco media/h264/traffic1_1080p.mp4
# live ZED X → Metis
DISPLAY=:0 PYTHONPATH=$PWD sg zed -c \
  "/opt/av-env/bin/python ~/Documents/jetson-rt-stack/scripts/demo_zedx_metis.py"
```

## Inference pipeline (the byte path)

```
ZED X (2x 1920x1200@60) ──MIPI──> Tegra ISP
                          │   debayer, white balance (NVMM buffer)
                          ▼
                  /dev/dma_heap/linux,cma  ←── shared zero-copy buffer
                          │
              ┌───────────┴────────────┐
              ▼                        ▼
       ZED SDK stereo                detect_metis.py
       (GPU CUDA)                    (axelera.app)
              │                        │
       depth + odom                  YOLO bbox + class
              │                        │
              ▼                        ▼
    isaac_ros_visual_slam         /detections topic
       (cores 4-5, GPU)                │
              │                        │
       /vslam/odometry,                │
       /vslam/pose                     │
              │                        │
              └────┬───────────────────┘
                   ▼
         isaac_ros_nvblox  (3D voxel occupancy)
                   │
                   ▼
                 nav2  (Hybrid A* + DWB local planner)
                   │
                   ▼
                /cmd_vel
```

The diagram shows the intended byte path. Today the detect node receives frames over DDS from the wrapper's `/zed/zed_node/rgb/color/rect/image` topic (a copy, not a shared dma-heap buffer); zero-copy into the Metis remains a design goal, see [DMABUF zero-copy]({{ '/DMABUF_ZEROCOPY' | relative_url }}).

DDS uses FastDDS by default (`RMW_IMPLEMENTATION=rmw_fastrtps_cpp`, set in `/etc/profile.d/jetson-av-stack.sh`). The QoS profiles are:

- High-rate camera topics: `best_effort + keep_last + depth=1`
- State topics (vslam pose): `reliable + keep_last + depth=5`
- Maps (nvblox occupancy): `reliable + transient_local`

NIC tuning happens in [jetson_rt_tune.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/jetson_rt_tune.sh) via `tc qdisc replace dev … root fq`. It matters when multiple Jetsons share one DDS domain.

## Models

Voyager deploy artifacts are **relocatable directories**, not single `.ax`
files. [`install_mission_inference.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_mission_inference.sh)
deploys the network (or reuses the cache) and stages it:

```
/opt/jetson-av/models/
└── yolov5s-v7-coco/                  ← one directory per network
    ├── yolov5s-v7-coco.axnet        ← runtime descriptor
    └── yolov5s-v7-coco/
        ├── model_info.json
        ├── quantized/…              ← quantized weights + postprocess graph
        └── 4/                       ← per-core-count compiled variant
```

The detect node resolves it via
`create_inference_stream(network=$DETECT_NETWORK, build_root=$DETECT_BUILD_ROOT,
aipu_cores=4)`, reading `DETECT_NETWORK` and `DETECT_BUILD_ROOT` from
`/etc/jetson-av/mission.conf`; `AXELERA_FRAMEWORK` (default
`/home/j/voyager-sdk`) locates the Voyager checkout that provides `axelera.app`.
Compile new networks once with `deploy.py <name> --aipu-cores 4` (anywhere:
artifacts copy across machines), stage them with
`sudo DETECT_NETWORK=<name> bash scripts/install_mission_inference.sh` (the
installer reads the network name from the environment, not from
`mission.conf`), then set `DETECT_NETWORK=<name>` in
`/etc/jetson-av/mission.conf`.

## Health checks per subsystem

Add to your monitoring stack or run manually:

```bash
# Camera publishing?
ros2 topic hz /zed/zed_node/rgb/color/rect/image   # wrapper >= 5.1 topic name

# Detector running?
ros2 topic hz /detections                    # should match camera Hz

# SLAM converged?
ros2 topic echo /visual_slam/tracking/vo_pose --once   # non-zero pose

# Map building?
ros2 topic hz /nvblox/static_occupancy

# Planner running?
ros2 service list | grep -i nav2

# Black-box recording?
ls /var/log/jetson-av/flights/$(ls -t /var/log/jetson-av/flights | head -1)/bag/
```

## Troubleshooting

### `ros2 launch` fails with "package not found"

The stack environment was not sourced. Open a fresh shell, or source it directly:

```bash
source /etc/profile.d/jetson-av-stack.sh
ros2 pkg list | grep <package>
```

### Mission service does not start

```bash
journalctl -u jetson-av-mission.service -n 50
sudo /usr/local/bin/launch_av_mission.sh --dry-run    # print what it would do
```

The most common cause is a referenced ROS package that is not installed. The launcher prints a `WARN: ... not installed` line for each missing component and skips it.

### High latency or drops in DDS

[jetson_first_boot.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/jetson_first_boot.sh) tunes the UDP buffers (`net.core.rmem_max` and `net.core.wmem_max` to `2147483647`, roughly 2 GB). Check the live values:

```bash
sudo sysctl net.core.rmem_max
sudo sysctl net.core.wmem_max
```

If they have reverted to defaults, re-run `sudo sysctl -p`.

### Inference latency too high

Confirm the Metis is alive and actually doing the work (requires a provisioned `/opt/av-env`, see [Installation](#installation)):

```bash
date                                    # must be >= 2020; 1970 = dead NPU (H-13)
/opt/av-env/bin/axdevice                # expect "Device 0: metis-..." with flver/clock
lsmod | grep metis                      # kernel module loaded
grep msi-metis /proc/interrupts         # MSI counts should climb while inferring
```

If `axdevice` sees no device or the MSI counts stay at 0, work through [Operations]({{ '/OPERATIONS' | relative_url }}#3-metis-npu-is-it-alive) §3 and [Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg) H-13. If the `metis` module is not loaded or the device node permissions are wrong, see [Drivers]({{ '/DRIVERS' | relative_url }}#35-udev-rules), section 3.5 (udev rules) and section 3.6 (verification on target).

### nvblox memory growth

Voxel maps grow without bound. Set a limit in your nvblox launch file (the `max_distance` parameter), or restart the service periodically during long flights.

## Future work

- **Pre-compile mission models at bake time**: currently a manual step.
- **Per-mission config presets**: `mission-bench.conf`, `mission-flight.conf`,
  symlink `/etc/jetson-av/mission.conf` to the active one.
- **DeepStream multi-stream**: for surveying with N cameras feeding one
  pipeline.
