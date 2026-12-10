#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "nvtypes.h"
#include "nvmisc.h"
#include "nv_escape.h"
#include "nv-ioctl.h"
#include "nv-ioctl-numbers.h"
#include "nvos.h"
#include "class/cl0000.h"
#include "class/cl0040.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl50a0.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"

#define CTL_DEV "/dev/nvidiactl"

static int nv_ioctl_cmd(int fd, uint32_t nr, void *params, size_t size)
{
    unsigned long req = _IOC(_IOC_READ | _IOC_WRITE, NV_IOCTL_MAGIC, nr, size);
    int r = ioctl(fd, req, params);
    if (r < 0) {
        fprintf(stderr, "ioctl(nr=0x%x, size=%zu) errno=%d (%s)\n",
                nr, size, errno, strerror(errno));
    }
    return r;
}

static uint32_t rm_alloc(int ctl_fd, NvHandle hRoot, NvHandle hParent,
                         NvHandle hNew, NvV32 hClass, void *parms,
                         NvU32 parms_size, NvHandle *out_handle)
{
    NVOS21_PARAMETERS p;
    memset(&p, 0, sizeof(p));
    p.hRoot = hRoot;
    p.hObjectParent = hParent;
    p.hObjectNew = hNew;
    p.hClass = hClass;
    p.pAllocParms = NV_PTR_TO_NvP64(parms);
    p.paramsSize = parms_size;
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_RM_ALLOC, &p, sizeof(p)) < 0)
        return 0xFFFFFFFFu;
    if (out_handle)
        *out_handle = p.hObjectNew;
    return p.status;
}

static uint32_t rm_free(int ctl_fd, NvHandle hRoot, NvHandle hParent, NvHandle hObj)
{
    NVOS00_PARAMETERS p;
    memset(&p, 0, sizeof(p));
    p.hRoot = hRoot;
    p.hObjectParent = hParent;
    p.hObjectOld = hObj;
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_RM_FREE, &p, sizeof(p)) < 0)
        return 0xFFFFFFFFu;
    return p.status;
}

static uint32_t rm_control(int ctl_fd, NvHandle hClient, NvHandle hObj,
                           NvV32 cmd, void *params, NvU32 size)
{
    NVOS54_PARAMETERS p;
    memset(&p, 0, sizeof(p));
    p.hClient = hClient;
    p.hObject = hObj;
    p.cmd = cmd;
    p.params = NV_PTR_TO_NvP64(params);
    p.paramsSize = size;
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_RM_CONTROL, &p, sizeof(p)) < 0)
        return 0xFFFFFFFFu;
    return p.status;
}

static uint32_t rm_map_dma(int ctl_fd, NvHandle hClient, NvHandle hDev,
                           NvHandle hVirt, NvHandle hPhys, NvU64 off,
                           NvU64 len, NvV32 flags, NvU64 *dma_off)
{
    NVOS46_PARAMETERS p;
    memset(&p, 0, sizeof(p));
    p.hClient = hClient;
    p.hDevice = hDev;
    p.hDma = hVirt;
    p.hMemory = hPhys;
    p.offset = off;
    p.length = len;
    p.flags = flags;
    p.dmaOffset = dma_off ? *dma_off : 0;
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_RM_MAP_MEMORY_DMA, &p, sizeof(p)) < 0)
        return 0xFFFFFFFFu;
    if (dma_off)
        *dma_off = p.dmaOffset;
    return p.status;
}

static uint32_t rm_unmap_dma(int ctl_fd, NvHandle hClient, NvHandle hDev,
                             NvHandle hVirt, NvHandle hPhys, NvV32 flags,
                             NvU64 dma_off, NvU64 size)
{
    NVOS47_PARAMETERS p;
    memset(&p, 0, sizeof(p));
    p.hClient = hClient;
    p.hDevice = hDev;
    p.hDma = hVirt;
    p.hMemory = hPhys;
    p.flags = flags;
    p.dmaOffset = dma_off;
    p.size = size;
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_RM_UNMAP_MEMORY_DMA, &p, sizeof(p)) < 0)
        return 0xFFFFFFFFu;
    return p.status;
}

static void print_ts(void)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    printf("[%02d:%02d:%02d.%06ld] ", tm.tm_hour, tm.tm_min, tm.tm_sec,
           ts.tv_nsec / 1000);
}

static void nap_ms(long ms)
{
    struct timespec req = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&req, NULL);
}

static int run_sequence(const char *label, int sparse_flag, int unmap_kind)
{
    /*
     * unmap_kind:
     *   0 = control (clean full unmap of mapped chunk)
     *   1 = partial 2 MiB-aligned unmap ([base, base+0x200000) of 4 MiB)
     *   2 = partial unmap 0xD0000 bytes straddling 2 MiB boundary ([base+0x150000, base+0x220000))
     *       followed by overlap re-map + unmap probes
     */
    int ctl_fd = open(CTL_DEV, O_RDWR);
    if (ctl_fd < 0) {
        perror("open /dev/nvidiactl");
        return 1;
    }

    nv_ioctl_rm_api_version_t ver;
    memset(&ver, 0, sizeof(ver));
    ver.cmd = NV_RM_API_VERSION_CMD_QUERY;
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_CHECK_VERSION_STR, &ver, sizeof(ver)) < 0) {
        close(ctl_fd);
        return 1;
    }
    ver.cmd = NV_RM_API_VERSION_CMD_STRICT;
    nv_ioctl_cmd(ctl_fd, NV_ESC_CHECK_VERSION_STR, &ver, sizeof(ver));

    nv_ioctl_card_info_t cards[32];
    memset(cards, 0, sizeof(cards));
    if (nv_ioctl_cmd(ctl_fd, NV_ESC_CARD_INFO, cards, sizeof(cards)) < 0) {
        close(ctl_fd);
        return 1;
    }
    NvU32 gpu_id = 0;
    NvU32 minor_num = 0;
    for (int i = 0; i < 32; i++) {
        if (cards[i].valid) {
            gpu_id = cards[i].gpu_id;
            minor_num = cards[i].minor_number;
            break;
        }
    }
    if (gpu_id == 0) {
        fprintf(stderr, "[%s] no valid GPU in CARD_INFO\n", label);
        close(ctl_fd);
        return 1;
    }
    char dev_path[64];
    snprintf(dev_path, sizeof(dev_path), "/dev/nvidia%u", minor_num);
    int dev_fd = open(dev_path, O_RDWR);
    if (dev_fd < 0) {
        perror(dev_path);
        close(ctl_fd);
        return 1;
    }
    nv_ioctl_cmd(ctl_fd, NV_ESC_ATTACH_GPUS_TO_FD, &gpu_id, sizeof(gpu_id));

    NvHandle hClient = 0x10000001u;
    NvHandle hDev = 0x20000001u;
    NvHandle hSub = 0x20000002u;
    NvHandle hVirt = 0x30000001u;
    NvHandle hPhys = 0x30000002u;

    uint32_t st = rm_alloc(ctl_fd, hClient, hClient, hClient, NV01_ROOT, NULL, 0, &hClient);
    if (st != 0) {
        fprintf(stderr, "[%s] alloc root failed: 0x%x\n", label, st);
        close(dev_fd);
        close(ctl_fd);
        return 1;
    }

    NV0000_CTRL_GPU_ATTACH_IDS_PARAMS attach;
    memset(&attach, 0, sizeof(attach));
    attach.gpuIds[0] = gpu_id;
    attach.gpuIds[1] = NV0000_CTRL_GPU_INVALID_ID;
    st = rm_control(ctl_fd, hClient, hClient, NV0000_CTRL_CMD_GPU_ATTACH_IDS,
                    &attach, sizeof(attach));
    if (st != 0) {
        fprintf(stderr, "[%s] attach gpuId 0x%x failed: 0x%x\n", label, gpu_id, st);
        goto free_client;
    }

    NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS idinfo;
    memset(&idinfo, 0, sizeof(idinfo));
    idinfo.gpuId = gpu_id;
    st = rm_control(ctl_fd, hClient, hClient, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2,
                    &idinfo, sizeof(idinfo));
    if (st != 0) {
        fprintf(stderr, "[%s] GET_ID_INFO_V2 failed: 0x%x\n", label, st);
        goto free_client;
    }

    NV0080_ALLOC_PARAMETERS devp;
    memset(&devp, 0, sizeof(devp));
    devp.deviceId = idinfo.deviceInstance;
    st = rm_alloc(ctl_fd, hClient, hClient, hDev, NV01_DEVICE_0, &devp, sizeof(devp), NULL);
    if (st != 0) {
        fprintf(stderr, "[%s] alloc NV01_DEVICE_0 failed: 0x%x\n", label, st);
        goto free_client;
    }

    NV2080_ALLOC_PARAMETERS subp;
    memset(&subp, 0, sizeof(subp));
    subp.subDeviceId = idinfo.subDeviceInstance;
    st = rm_alloc(ctl_fd, hClient, hDev, hSub, NV20_SUBDEVICE_0, &subp, sizeof(subp), NULL);
    if (st != 0) {
        fprintf(stderr, "[%s] alloc NV20_SUBDEVICE_0 failed: 0x%x\n", label, st);
        goto free_client;
    }

    /* Allocate 8 MiB virtual range (2 MiB aligned) */
    NV_MEMORY_ALLOCATION_PARAMS vp;
    memset(&vp, 0, sizeof(vp));
    vp.owner = 0x52455052u;
    vp.type = NVOS32_TYPE_IMAGE;
    vp.flags = NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE |
               (sparse_flag ? NVOS32_ALLOC_FLAGS_SPARSE : 0u);
    vp.attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _HUGE);
    vp.attr2 = DRF_DEF(OS32, _ATTR2, _PAGE_SIZE_HUGE, _2MB);
    vp.size = 8ULL * 1024 * 1024;
    vp.alignment = 2ULL * 1024 * 1024;
    st = rm_alloc(ctl_fd, hClient, hDev, hVirt, NV50_MEMORY_VIRTUAL, &vp, sizeof(vp), NULL);
    printf("[%s] alloc virt (8 MiB, sparse=%d) -> status=0x%x offset=0x%llx limit=0x%llx\n",
           label, sparse_flag, st, (unsigned long long)vp.offset, (unsigned long long)vp.limit);
    if (st != 0)
        goto free_client;

    /* Allocate 4 MiB VRAM (2 MiB huge unless unmap_kind == 14 uses 64K BIG) */
    NV_MEMORY_ALLOCATION_PARAMS pp;
    memset(&pp, 0, sizeof(pp));
    pp.owner = 0x52455052u;
    pp.type = NVOS32_TYPE_IMAGE;
    pp.flags = NVOS32_ALLOC_FLAGS_NO_SCANOUT | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
    if (unmap_kind == 14) {
        pp.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) |
                  DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG);
        pp.alignment = 64ULL * 1024;
    } else {
        pp.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) |
                  DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) |
                  DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _HUGE);
        pp.attr2 = DRF_DEF(OS32, _ATTR2, _PAGE_SIZE_HUGE, _2MB);
        pp.alignment = 2ULL * 1024 * 1024;
    }
    pp.size = 4ULL * 1024 * 1024;
    st = rm_alloc(ctl_fd, hClient, hDev, hPhys, NV01_MEMORY_LOCAL_USER, &pp, sizeof(pp), NULL);
    printf("[%s] alloc phys (4 MiB, kind=%d) -> status=0x%x size=0x%llx\n",
           label, unmap_kind, st, (unsigned long long)pp.size);
    if (st != 0)
        goto free_client;

    /* Map full 4 MiB at base of hVirt */
    NvU64 base_va = 0;
    NvV32 map_flags = DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _FALSE) |
                      ((unmap_kind == 14) ? DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _BIG)
                                          : DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _DEFAULT));
    st = rm_map_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, 4ULL * 1024 * 1024,
                    map_flags, &base_va);
    printf("[%s] map 4 MiB -> status=0x%x base_va=0x%llx\n",
           label, st, (unsigned long long)base_va);
    if (st != 0)
        goto free_client;

    if (unmap_kind == 0) {
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, base_va, 0);
        printf("[%s] control full unmap -> status=0x%x\n", label, st);
    } else if (unmap_kind == 1) {
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, base_va, 0x200000ULL);
        printf("[%s] partial 2 MiB-aligned unmap [0x%llx..+0x200000) -> status=0x%x\n",
               label, (unsigned long long)base_va, st);
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, base_va + 0x200000ULL, 0x200000ULL);
        printf("[%s] partial unmap remainder -> status=0x%x\n", label, st);
    } else if (unmap_kind >= 10) {
        /* Targeted minimal sub-cases */
        NvU64 cut_va = (unmap_kind == 10) ? (base_va + 0x100000ULL)
                     : (unmap_kind == 15) ? base_va
                                          : (base_va + 0x150000ULL);
        NvU64 cut_len = (unmap_kind == 15) ? 0x200000ULL : 0xD0000ULL;

        print_ts();
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, cut_va, cut_len);
        printf("[%s] A) partial unmap [0x%llx..+0x%llx) -> status=0x%x\n",
               label, (unsigned long long)cut_va, (unsigned long long)cut_len, st);
        fflush(stdout);
        nap_ms(50);

        if (unmap_kind == 10 || unmap_kind == 12 || unmap_kind == 14 || unmap_kind == 15) {
            NvU64 map_len = 0xD0000ULL;
            NvHandle hPhysSmall = 0x30000003u;
            NV_MEMORY_ALLOCATION_PARAMS sp;
            memset(&sp, 0, sizeof(sp));
            sp.owner = 0x52455052u;
            sp.type = NVOS32_TYPE_IMAGE;
            sp.flags = NVOS32_ALLOC_FLAGS_NO_SCANOUT;
            sp.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) |
                      DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG);
            sp.size = map_len;
            rm_alloc(ctl_fd, hClient, hDev, hPhysSmall, NV01_MEMORY_LOCAL_USER, &sp, sizeof(sp), NULL);

            NvU64 remap_va = (unmap_kind == 15) ? base_va : cut_va;
            print_ts();
            st = rm_map_dma(ctl_fd, hClient, hDev, hVirt, hPhysSmall, 0, map_len,
                            DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE) |
                                DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _BIG),
                            &remap_va);
            printf("[%s] B) small map [0x%llx..+0x%llx) -> status=0x%x out_va=0x%llx\n",
                   label, (unsigned long long)((unmap_kind == 15) ? base_va : cut_va),
                   (unsigned long long)map_len, st, (unsigned long long)remap_va);
            fflush(stdout);
            nap_ms(50);
        }
        if (unmap_kind == 13) {
            print_ts();
            st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, base_va, 0x150000ULL);
            printf("[%s] C) left unmap [0x%llx..+0x150000) -> status=0x%x\n",
                   label, (unsigned long long)base_va, st);
            fflush(stdout);
            nap_ms(50);
        }
        print_ts();
        printf("[%s] Z) calling rm_free(hClient)\n", label);
        fflush(stdout);
    } else {
        NvU64 cut_va = base_va + 0x150000ULL;
        NvU64 cut_len = 0xD0000ULL;

        print_ts();
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, cut_va, cut_len);
        printf("[%s] 1) partial straddle unmap [0x%llx..+0x%llx) -> status=0x%x\n",
               label, (unsigned long long)cut_va, (unsigned long long)cut_len, st);
        fflush(stdout);
        nap_ms(50);

        /* Allocate a 0xD0000 64K-page phys allocation to see exact node range on overlap remap */
        NvHandle hPhysSmall = 0x30000003u;
        NV_MEMORY_ALLOCATION_PARAMS sp;
        memset(&sp, 0, sizeof(sp));
        sp.owner = 0x52455052u;
        sp.type = NVOS32_TYPE_IMAGE;
        sp.flags = NVOS32_ALLOC_FLAGS_NO_SCANOUT;
        sp.attr = DRF_DEF(OS32, _ATTR, _LOCATION, _VIDMEM) |
                  DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG);
        sp.size = cut_len;
        uint32_t sst = rm_alloc(ctl_fd, hClient, hDev, hPhysSmall, NV01_MEMORY_LOCAL_USER,
                                &sp, sizeof(sp), NULL);
        printf("[%s]    alloc small phys (0x%llx) -> status=0x%x actual=0x%llx\n",
               label, (unsigned long long)cut_len, sst, (unsigned long long)sp.size);

        NvU64 remap_va = cut_va;
        print_ts();
        st = rm_map_dma(ctl_fd, hClient, hDev, hVirt, hPhysSmall, 0, cut_len,
                        DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE) |
                            DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _BIG),
                        &remap_va);
        printf("[%s] 2) overlap small map [0x%llx..+0x%llx) -> status=0x%x out_va=0x%llx\n",
               label, (unsigned long long)cut_va, (unsigned long long)cut_len,
               st, (unsigned long long)remap_va);
        fflush(stdout);
        nap_ms(50);

        NvU64 orig_remap_va = cut_va;
        print_ts();
        st = rm_map_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0x150000ULL, cut_len,
                        DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE), &orig_remap_va);
        printf("[%s] 3) overlap orig remap [0x%llx..+0x%llx) -> status=0x%x out_va=0x%llx\n",
               label, (unsigned long long)cut_va, (unsigned long long)cut_len,
               st, (unsigned long long)orig_remap_va);
        fflush(stdout);
        nap_ms(50);

        print_ts();
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, cut_va, cut_len);
        printf("[%s] 4) second unmap [0x%llx..+0x%llx) -> status=0x%x\n",
               label, (unsigned long long)cut_va, (unsigned long long)cut_len, st);
        fflush(stdout);
        nap_ms(50);

        print_ts();
        st = rm_unmap_dma(ctl_fd, hClient, hDev, hVirt, hPhys, 0, base_va, 0x150000ULL);
        printf("[%s] 5) left unmap [0x%llx..+0x150000) -> status=0x%x\n",
               label, (unsigned long long)base_va, st);
        fflush(stdout);
        nap_ms(50);

        print_ts();
        printf("[%s] 6) calling rm_free(hClient)\n", label);
        fflush(stdout);
    }

free_client:
    rm_free(ctl_fd, hClient, hClient, hClient);
    print_ts();
    printf("[%s] 7) done rm_free(hClient)\n", label);
    close(dev_fd);
    close(ctl_fd);
    return 0;
}

int main(int argc, char **argv)
{
    int mode = (argc > 1) ? atoi(argv[1]) : 0;
    if (mode == 0 || mode == 1)
        run_sequence("control_full", 1, 0);
    if (mode == 0 || mode == 2)
        run_sequence("partial_2mib_aligned", 1, 1);
    if (mode == 0 || mode == 3)
        run_sequence("partial_straddle_sparse", 1, 2);
    if (mode == 0 || mode == 4)
        run_sequence("partial_straddle_nonsparse", 0, 2);
    if (mode == 5)
        run_sequence("min_non_straddle_remap", 1, 10);
    if (mode == 6)
        run_sequence("min_straddle_only_free", 1, 11);
    if (mode == 7)
        run_sequence("min_straddle_small_remap", 1, 12);
    if (mode == 8)
        run_sequence("min_straddle_left_unmap", 1, 13);
    if (mode == 9)
        run_sequence("control_64k_phys_straddle", 1, 14);
    if (mode == 10)
        run_sequence("partial_2mib_then_remap", 1, 15);
    return 0;
}
