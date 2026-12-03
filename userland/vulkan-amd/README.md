# RADV for the Galaxy A56's guest (Vulkan over virtio, Xclipse)

The Galaxy A56's GPU is a Samsung Xclipse (AMD RDNA). xnuhost already serves it to the guest as a virtio GPU DRM
native context of type `amdgpu` (`runtime/xnuhost/amdgpu`, `docs/gpu.md` section 8). This folder is the guest's
side: Mesa's RADV with its `amdgpu_virtio` winsys, talking to the hosted kernel through the accelerator's user
client instead of Linux's virtio-gpu ioctls. It plays the part Turnip plays on the Adreno path.

Mesa 26.3 already has the guest half of the protocol (`src/amd/common/virtio`, the same
`VIRTGPU_DRM_CONTEXT_AMDGPU` wire format as `runtime/xnuhost/amdgpu/src/amdgpu_virtio_proto.h`: the two headers
are identical apart from whitespace, checked 2026-12-03). What it lacked is a transport and a device list on Darwin.

| Path | What |
|---|---|
| `mesa/src/virtio/vdrm/vdrm_darwin.c` | the vdrm transport: `IOAcceleratorES`, open type `0x4149`, the `'NTNL'` tunnel and the `DROIDVM_VIRTGPU_*` methods of `external/NativeAdreno/DroidVMVirtgpuABI.h` (GET_CAPS, CONTEXT_INIT, CREATE_BLOB, MAP, EXECBUFFER with fences, WAIT_FENCE, RESOURCE_INFO, GEM_CLOSE). Also a `util_sync_provider`: DRM syncobjs do not exist here, so sync objects live in the process as "ring R reached fence F"; a GPU wait becomes a CPU wait before the submission. No dma-bufs, no sync files |
| `patches/0001-radv-darwin-virtgpu.patch` | the edits to Mesa: `vdrm.c` connects through the Darwin transport on `__APPLE__`, `vdrm/meson.build` builds only it there, `amdgpu_virtio_device.c` takes its sync provider, RADV lists one physical device with no DRM node (`physical_devices.enumerate`, fd -1 like vpipe) and takes its sync type from the device's provider when there is no fd |
| `build.sh` | `build.sh linux`: the patched tree for the Linux host; `build.sh`: libdrm 2.4.133 and RADV for arm64e iOS |

## State (2026-12-03)

- `vdrm_darwin.c` compiles with no warning (`-Wall -Wextra`) against Mesa's headers with a stand-in IOKit header
  (Linux clang, `-fsyntax-only`).
- The patched Mesa tree builds RADV for Linux (WSL, meson 1.7 and libdrm 2.4.133 from source, the options of
  `build.sh linux`; 795 steps, `libvulkan_radeon.so` linked): the non-Darwin paths still compile. Run by hand with
  those options, not through `build.sh` itself.
- **Not done:** the iOS build (the build machine had no iOS toolchain: `out/` with ld64, the SDK and the stubs was
  gone), the probe that lists the device and runs a NOP through RADV, any run on the phone.
- The guest is iOS 16.5 (20F66) and its shared cache is **arm64, not arm64e** (`dyld_v1   arm64`, the iPhone10,3
  cache). The dylib must be built for `arm64-apple-ios16.0` (`IOS_TARGET`, `IOS_MIN=16.0`) and linked against
  20F66's stubs, not `scripts/ios/env.sh`'s iOS 27 default. Those stubs were made on 2026-12-03 in the WSL tree
  (`out/ios16-tbd`, 2735 stubs, 0 failed, target `arm64-ios`): the cache was copied from the release image's
  `os.img` (`System/Cryptexes/OS/System/Library/Caches/com.apple.dyld`, apfs-fuse), its header's
  `symbolFileUUID` (offset 0x190) zeroed in the copy because the image has no `.symbols` subcache and `ipsw`
  refuses the cache without it, then `scripts/ios/make-tbds.py --cache out/ios16-cache/dyld_shared_cache_arm64
  --out out/ios16-tbd` (the existing Python script; `oneios-tool` has no stub command). IOKit's stub is at
  `System/Library/Frameworks/IOKit.framework/Versions/A/IOKit.tbd` (iOS 16's install name): the linker may need
  an `IOKit.framework/IOKit.tbd` link next to it.
- Still missing for the iOS build: the iPhoneOS SDK's headers (Xcode `.xip`, `xtool sdk install`). ld64 with TAPI
  is built (`scripts/setup/ios-toolchain.sh --ld`, ld64-956.6, 2026-12-03).
- Guesses to check on the phone: that the kernel's `WAIT_FENCE` answers `kIOReturnTimeout` (or Busy) for a fence
  not reached with timeout 0 (the sync provider polls with it), and that the host fences ring 0 submissions.
