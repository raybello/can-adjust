# Lightweight iOS Validation (`simbox` & Viewport Testing)

Apple's default Xcode iOS Simulator runtimes consume 8–40+ GiB of disk space. This document covers lightweight alternatives for validating the `can-adjust` iOS app (**CADJ-59** / **CADJ-26**).

## 1. Linux Hosts with KVM: [`anshpay/simbox`](https://github.com/anshpay/simbox)

On bare-metal Linux (`x86_64` or `aarch64` with `/dev/kvm` and Vulkan `/dev/udmabuf`), `simbox` runs unmodified ARM64 iOS simulators without a macOS VM or a 40 GiB Xcode installation:

```bash
git clone https://github.com/anshpay/simbox.git
cd simbox
# Follow simbox quickstart to initialize the slim 3.1 GiB iOS SDK & simulator runtime
```

> **Note for macOS hosts:** `simbox` requires Linux KVM (`/dev/kvm`) and Vulkan GPU passthrough. macOS ARM64 hosts (including Colima Linux VMs, which do not expose nested `/dev/kvm`) cannot run `simbox` directly.

## 2. macOS Hosts (Low Disk Space, No Apple Simulator)

Avoid downloading Apple's 8+ GiB CoreSimulator runtimes. Instead:

1. **Preflight physical-device signing & provisioning**:
   ```bash
   cd can-adjust_app/app
   ./tools/ios-preflight.sh
   ```
2. **Mobile layout & flow validation at iPhone viewport (`390×844`)** via Exact's web host + `can-adjust-sim`:
   ```bash
   ./tools/sim.sh &
   bun exact.mjs test web   # includes "a phone gets tabs instead of the rail" & "More" tests
   bun exact.mjs agent web --size 390x844 --storage iosval \
     "tap device-select" "tap connect-sim" "clock +1500 real" \
     "tap pair" "clock +2500 real" "tap tab-dash" "screenshot phone-dash.png"
   ```
3. **Physical iPhone run & BLE/Wi-Fi verification** (once provisioning profiles for `io.github.raybello.canadjust` and `com.exact.touches.xctrunner` are installed via Xcode automatic signing):
   ```bash
   DEVELOPMENT_TEAM=<TEAM_ID> bun exact.mjs ios --device --run
   DEVELOPMENT_TEAM=<TEAM_ID> bun exact.mjs test ios --device tools/device.test.contract
   ```
