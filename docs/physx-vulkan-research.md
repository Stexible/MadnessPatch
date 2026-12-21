# Alice PhysX GPU backend: CUDA-to-Vulkan investigation

Target: the PhysX 2.8.4 special Alice 2 build shipped with the game. The current investigation uses the user's DLL archive (2011-06-09 build).

## Decision: reuse pxvk, do not write a second CUDA-to-Vulkan runtime

An existing open-source project already implements the hard part:

- [Peter0x44/pxvk](https://github.com/Peter0x44/pxvk) replaces `nvcuda.dll`, implements the CUDA driver API and the private CUDA Runtime interfaces PhysX uses, compiles embedded PTX to SPIR-V, and executes it with Vulkan Compute.
- It supports 32-bit PhysX 2.7/2.8 applications, AMD/Intel/NVIDIA Vulkan devices, and has a documented Linux/Wine setup.
- Its compatibility table reports that the 2.8.4.9–2.8.4.12 runtime family compiles; PhysX 2.8.4 fluid kernels and cloth kernels are already exercised in other games.
- Its own roadmap still lists Alice: Madness Returns as a future target. Therefore the backend exists, but Alice's loader/runtime combination still needs validation.

Current reference build inspected: upstream commit `f09e8ba0d9dcb346a25d25ca83760aa9c234f8d8` (CI artifact run 49974753862). The Win32 package contains `PhysXLoader.dll`, `nvcuda.dll`, `pxvk-nvapi.dll`, and `pxvk.ini`. Its PE imports are limited to Windows system DLLs. The package is built for 32-bit Windows and runs inside Wine; upstream documents Wine testing.

## What is in Alice's current DLLs

- `PhysXCore.dll` imports `cudart32_30_9.dll` (CUDA Runtime 3.0.9).
- The DLL has an `.nvFatBi` registration section and 34 embedded NVIDIA CUDA ELF cubins in `.rdata`: 17 source translation units with SM 1.0/1.1/2.0 variants.
- The embedded objects are NVIDIA SASS machine code, not SPIR-V and not portable PTX. The file has no classic PTX fatbin records, no `.version` PTX directive and no `.entry` PTX functions. The existing pxvk PTX compiler cannot simply consume these cubins.
- The source paths and kernel symbols survive in the binary. The inventory and extractor are in `tools/physx-cubin-extractor.py`.

This rules out the naive route of handing Alice's current `PhysXCore.dll` to a generic PTX-to-SPIR-V compiler. We need Alice to load a compatible PhysX System Software core that contains PTX, or otherwise recover/reimplement the old cubin kernels.

## Alice's loader already has a System Software update identity

Static analysis of the supplied `PhysXLocal/PhysXLoader.dll` found:

- Its PDB path identifies the special Alice 2 build: `PhysXSDK\\2.8.4\\special\\Alice2\\bin\\win32\\PhysXLoader.pdb`.
- It exports the same ten PhysX loader entry points as pxvk's proxy.
- Its `NxCreatePhysicsSDK` path asks the PhysX update loader for `PhysXCore` using GUID `5A9F1682-9FE0-4c7f-A50E-5182B3C9EFEC`. A second GUID, `8F2594AC-F8B3-47f2-BDFC-86310FED9255`, is used for the cooking library.
- Historical PhysX System Software registry records show the first GUID mapped to `Engine\\5182B3C9EFEC\\PhysXCore.dll`. Old Alice GPU-PhysX setup reports also use that system core and remove the game's local `PhysXDevice.dll`, `PhysXCooking.dll`, and old CUDA runtime files.

This is the route worth testing: let the system PhysX loader resolve Alice's existing update GUID, and let pxvk provide the Vulkan CUDA driver. We have not yet verified which exact PhysXCore version the current 9.x installer maps to this GUID, or whether its PTX/kernel ABI matches Alice's special build. That is the main remaining compatibility check.

## Reversible Alice staging

`tools/install-alice-pxvk.sh` stages the upstream PXVK Win32 package into Alice's existing `PhysXLocal` loader directory:

1. Backs up the game's local `PhysXCore.dll`, `PhysXDevice.dll`, `PhysXCooking.dll`, `PhysXLocal/PhysXLoader.dll`, and optional old `cudart.dll` / `cudart32_30_9.dll`.
2. Places pxvk's `PhysXLoader.dll`, `nvcuda.dll`, and `pxvk-nvapi.dll` beside the loader in `PhysXLocal`.
3. Enables a log at `PhysXLocal/pxvk.log` and selects the Radeon device.
4. Has a matching `restore` command. It refuses to overwrite existing backups or remove files if it cannot find a PXVK backup.

Usage on Linux:

```bash
bash tools/install-alice-pxvk.sh install \
  "/media/stexible/data/Games/Alice Madness Returns/Game/Alice2/Binaries/Win32" \
  "/path/to/pxvk-f09e8ba.zip"

# Restore the original game DLLs:
bash tools/install-alice-pxvk.sh restore \
  "/media/stexible/data/Games/Alice Madness Returns/Game/Alice2/Binaries/Win32"
```

The package zip is the upstream CI build, not a MadnessPatch binary. The script only stages files; it does not install PhysX System Software or alter the Wine prefix.

## Runtime requirements and success criteria

- Install NVIDIA PhysX System Software 9.x into the same Wine prefix used to launch Alice. Upstream's current Linux guide uses 9.26.0703 and a 32-bit Windows PXVK build.
- Launch Alice normally through Wine after staging. The proxy loader in `PhysXLocal` loads pxvk's `nvcuda.dll` from that same directory.
- A successful hardware path should log the selected Radeon Vulkan device, CUDA context creation, module loads, kernel launches and periodic launch statistics. An `init` line alone means PhysX still selected the CPU path; an unsupported module/kernel error means the mapped PhysXCore/PTX ABI needs further work.
- Do not call this fixed until the log shows fluid kernels dispatching on the RX 570 and the game is visually stable. Alice is not yet an upstream pxvk compatibility target.

## Existing CUDA kernel map

The embedded CUDA source units include fluid force, density, particle integration, particle sorting/cell ranges, radix sort, box/convex/triangle/capsule collision, static/dynamic response, collision constraints, plus deformable update/solver/self-collision/collision. The exact source paths and extracted ELF objects are generated by `tools/physx-cubin-extractor.py`.

The practical priority is now to validate pxvk against Alice's update-loader-selected PhysXCore. Only if the system runtime cannot supply a compatible PTX build should we start porting individual legacy cubins ourselves.
