# Alice PhysX GPU backend: CUDA-to-Vulkan investigation

Target: the PhysX 2.8.4 special Alice 2 build shipped with the game. The current investigation uses the user's `PhysXCore.dll` and `PhysXDevice.dll` dump (2011-06-09 build).

## Confirmed binary facts

- `PhysXCore.dll` imports `cudart32_30_9.dll` directly. Its imported CUDA Runtime API surface includes allocation/free, host allocation/free, synchronous/asynchronous copies, memset, streams, events, device properties, texture binding, fatbinary registration, function registration, kernel argument setup, launch configuration, and `cudaLaunch`.
- `PhysXCore.dll` has an `.nvFatBi` registration section and embedded NVIDIA CUDA ELF cubins in `.rdata`.
- The embedded cubins are ELF32 little-endian objects for NVIDIA's CUDA ELF machine (`e_machine = 0x00BE`), not SPIR-V and not source PTX. The extracted machine-code sections are `.text.*` sections.
- The embedded set contains 34 cubin ELF objects for 17 CUDA source translation units. Most have `sm_20` + `sm_10` variants; the triangle-collision unit has `sm_20` + `sm_11`.
- Embedded debug/source strings preserve original relative source paths and kernel symbols. This gives us a map of the original GPU pipeline even though the original `.cu` sources are not shipped.
- `PhysXDevice.dll` exports `physxDevInit`, `physxDevGet`, `physxDevGetCudaOrdinal`, `physxDevGetHwSelection`, `physxDevClose`, and `physxDevErrorString`. It dynamically loads `nvcuda.dll` and probes NVIDIA driver functions including device count, name, compute capability, properties, attributes, and total memory. This is a separate NVIDIA-device gate from the CUDA Runtime imports in PhysXCore.

## Embedded CUDA source units

| Pipeline area | Embedded source path |
| --- | --- |
| Fluid force | `KernelFluidCalcForce/kernelFluidCalcForce.cu` |
| Fluid density | `KernelFluidCalcDensity/KernelFluidCalcDensity.cu` |
| Particle integration | `KernelFluidSimpleParticle/KernelFluidSimpleParticle.cu` |
| Particle sorting / cell ranges | `KernelFluidSortParticles/KernelFluidSortParticles.cu` |
| Radix sort | `KernelRadixSort/PxgRadixSort.cu` |
| Fluid box collision | `KernelFluidCollision/KernelFluidBoxCollision.cu` |
| Fluid convex collision | `KernelFluidCollision/KernelFluidConvexCollision.cu` |
| Fluid triangle collision (SM 1.0) | `KernelFluidCollision/KernelFluidTriangleCollision_sm10.cu` |
| Fluid static response | `KernelFluidCollision/KernelStaticResponse.cu` |
| Fluid dynamic response | `KernelFluidCollision/KernelDynamicResponse.cu` |
| Fluid capsule collision | `KernelFluidCollision/KernelFluidCapsuleCollision.cu` |
| Fluid collision constraints | `KernelFluidCollision/KernelCollisionConstraint.cu` |
| Fluid triangle collision (SM 1.1) | `KernelFluidCollision/KernelFluidTriangleCollision_sm11.cu` |
| Deformable update | `KernelDeformableUpdate/PxgCudaDeformableUpdate.cu` |
| Deformable solver | `KernelDeformableSolver/PxgCudaDeformableSolver.cu` |
| Deformable self-collision | `KernelDeformableSelfCollision/PxgCudaDeformableSelfCollision.cu` |
| Deformable collision | `KernelDeformableCollision/PxgCudaDeformableCollision.cu` |

## What this means for a Vulkan backend

A Vulkan compute backend is still a viable direction, but it is **not** a binary translation switch. The embedded cubins are NVIDIA SASS machine code for old SM 1.x/2.0 architectures. An AMD GPU cannot execute them, and a Vulkan driver cannot load them as SPIR-V. There is no evidence in this DLL dump of portable PTX that could simply be recompiled to SPIR-V.

The practical route is therefore:

1. Reconstruct the CUDA Runtime call/registration/launch contract used by this exact PhysX build.
2. Trace which registered kernels and buffers are actually used by Alice's High PhysX path.
3. Reimplement the required kernels as Vulkan compute shaders (SPIR-V), preserving buffer layouts, argument packing, ordering, and synchronization.
4. Add a narrow compatibility layer for the subset of CUDA Runtime calls PhysXCore actually uses, or hook the relevant PhysX GPU dispatch layer and route those operations to a Vulkan backend.
5. Keep the original CPU PhysX path as a fallback for unsupported operations and for safe rollback.

The best first vertical slice is the fluid particle pipeline: hash/cell generation, radix sort/reorder, density, force, particle update, then collision/response. It must be ported as a dependency-ordered pipeline, not as isolated kernels. Collision with scene geometry is likely the most involved later stage.

## Extraction utility

`tools/physx-cubin-extractor.py` extracts embedded CUDA ELF objects from the supplied `PhysXCore.dll` and writes an `inventory.json` with file offsets, sizes, source paths, symbols, architecture flags, and `.text` section metadata. It uses only Python's standard library.

```bash
python3 tools/physx-cubin-extractor.py /path/to/PhysXCore.dll -o physx-cubins
```

The extractor is a reverse-engineering aid; it does not translate SASS to SPIR-V and does not patch the game.

## Immediate next engineering steps

- Add a diagnostic trace around the CUDA Runtime import surface and the `physxDevInit` result to establish whether High reaches CUDA initialization, and which GPU kernels are registered/launched on the user's Wine/RX 570 setup.
- Decode embedded cubin metadata and launch parameters for the fluid kernels; use original kernel symbols and source paths as stable identifiers.
- Build a standalone Vulkan prototype for one kernel and validate it against a CPU reference before integrating with the 32-bit game process.
- Do not claim GPU acceleration until the game log proves the Vulkan path dispatched work and the output is validated against the original CPU/GPU result.
