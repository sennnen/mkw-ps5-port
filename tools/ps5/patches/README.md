# Patches to the driver sources

Our changes to the third-party trees the PS5 build uses. Those trees live outside this repository
(`PS5_MESA_DIR`, `PS5_VULKAN_DIR` in `config/local.env`; docs/DEPENDENCIES.md); each change is a local commit there
and a patch here, so a fresh checkout can be brought to the same state with `git am`.

| Patch | Applies to | What it does | Decision |
|---|---|---|---|
| `ps5_mesa-videoout-handle.patch` | PS5_Mesa at `0f86253f674` | `wsi_videoout_handle()`: the title reads VideoOut's vblank and flip status on RADV's own handle (the display clock) | D-095 |
| `ps5_mesa-videoout-vrr-hdr.patch` | PS5_Mesa after the one above | 119.88 Hz kept for a VRR title when the display idles in its VRR range before the first flip; an HDR10 surface format (A2B10G10R10 in ST 2084: an SDR set changed in place to VideoOut format `0x8100070422000000`); the WSI's messages kept for `wsi_videoout_messages()` | D-126, D-130, D-133 |
| `ps5_vulkan-build-radv.patch` | PS5_Vulkan's `tools/build-radv.sh` | builds PS5_Mesa at the commit with both patches, and keeps the driver UUID (`radv_build_id`) at `cc0d2bd7994`'s so pipeline caches and the seed stay valid (the patches change only the WSI) | D-126, D-133 |
| `ps5_mesa-host-model-portable.patch` | the host-model copy `tools/ps5/build-radv-host.sh` makes | the host model of the PS5 winsys builds on a non-x86 host (the Mac's container) | D-102 |

Order for a fresh PS5_Mesa checkout: `git checkout 0f86253f674`, then `git am` the handle patch and the VRR/HDR patch;
PS5_Vulkan: `git am ps5_vulkan-build-radv.patch` (its `mesa_revision` must then be the resulting commit: edit it if the
hashes differ). Then `tools/ps5/container-setup.sh` copies both trees into the build volume and
`bash tools/build-radv.sh release` builds RADV there (docs/BUILD.md).

## Licences

- `ps5_vulkan-build-radv.patch` changes PS5_Vulkan's `tools/build-radv.sh` (Copyright (C) 2026 Mihawk-99,
  GPL-3.0-or-later) and carries lines of it: it is GPL-3.0-or-later, as that file is and as this repository is
  (`LICENSE`, D-138).
- The three `ps5_mesa-*.patch` files change MIT files of PS5_Mesa (`SPDX-License-Identifier: MIT` in
  `src/vulkan/wsi/wsi_common_videoout.c` and `src/amd/vulkan/winsys/ps5/`). Copyright (C) 2026 the mkw-ps5-port
  authors; they are offered under the MIT licence, like the files they change, so that they can go to PS5_Mesa.
