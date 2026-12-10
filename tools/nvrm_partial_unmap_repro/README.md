# VirtualMemory Sub-Page Partial Unmap Regression Test

Reproducer and regression checks for RM `virtmemUnmapFrom_IMPL` allowing
sub-page partial `NV_ESC_RM_UNMAP_MEMORY_DMA` cuts on `2 MiB` (`_PAGE_SIZE_HUGE`)
mappings:

- `repro_vk_sparse.c`: Vulkan `vkQueueBindSparse` baseline (`alignment=0x10000`).
- `repro_nvrm_partial_unmap.c`: direct `/dev/nvidiactl` + `/dev/nvidia0` RM IOCTL tests:
  - Mode `9`: `64 KiB` (`_PAGE_SIZE_BIG`) straddling partial unmap + remap (control, passes).
  - Mode `10`: `2 MiB`-aligned partial unmap + remap (control, passes).
  - Mode `7`: `2 MiB`-straddling `0xD0000` partial unmap + remap (triggers `intermapRegisterDmaMapping` + `gpu_vaspace.c:4155/1846` on unpatched RM; expects `NV_ERR_INVALID_ARGUMENT` `0x1f` without assertions once patched).

Run against live loaded modules:

```bash
chmod +x run_regression.sh
./run_regression.sh --expect-bug   # passes on unpatched driver when bug triggers
./run_regression.sh                # passes on patched driver (0x1f, 0 assertions)
```
