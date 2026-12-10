#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK_VK(call)                                                         \
    do {                                                                       \
        VkResult _r = (call);                                                  \
        if (_r != VK_SUCCESS) {                                                \
            fprintf(stderr, "FAIL %s -> VkResult %d at %s:%d\n", #call, _r,     \
                    __FILE__, __LINE__);                                       \
            goto cleanup;                                                      \
        }                                                                      \
    } while (0)

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *props,
                              uint32_t type_bits, VkMemoryPropertyFlags req)
{
    for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (props->memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    return UINT32_MAX;
}

static VkResult bind_range(VkQueue queue, VkBuffer buf, VkDeviceSize res_off,
                           VkDeviceSize size, VkDeviceMemory mem,
                           VkDeviceSize mem_off)
{
    VkSparseMemoryBind mem_bind = {
        .resourceOffset = res_off,
        .size = size,
        .memory = mem,
        .memoryOffset = mem_off,
        .flags = 0,
    };
    VkSparseBufferMemoryBindInfo buf_bind = {
        .buffer = buf,
        .bindCount = 1,
        .pBinds = &mem_bind,
    };
    VkBindSparseInfo info = {
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .bufferBindCount = 1,
        .pBufferBinds = &buf_bind,
    };
    VkResult r = vkQueueBindSparse(queue, 1, &info, VK_NULL_HANDLE);
    if (r == VK_SUCCESS)
        r = vkQueueWaitIdle(queue);
    return r;
}

static void run_case(const char *label, VkQueue queue, VkDevice dev,
                     uint32_t mem_type, VkDeviceSize buf_size,
                     VkBufferCreateFlags flags, int straddle_2mib)
{
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .flags = flags,
        .size = buf_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vkCreateBuffer(dev, &bci, NULL, &buf) != VK_SUCCESS) {
        fprintf(stderr, "[%s] vkCreateBuffer failed\n", label);
        return;
    }

    VkMemoryRequirements reqs;
    vkGetBufferMemoryRequirements(dev, buf, &reqs);
    printf("[%s] reqs.size=0x%llx reqs.alignment=0x%llx memBits=0x%x\n",
           label, (unsigned long long)reqs.size,
           (unsigned long long)reqs.alignment, reqs.memoryTypeBits);

    VkDeviceSize phys_size = 4ULL * 1024 * 1024;
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = phys_size,
        .memoryTypeIndex = mem_type,
    };
    if ((reqs.memoryTypeBits & (1u << mem_type)) == 0) {
        printf("[%s] mem_type %u unsupported for buffer\n", label, mem_type);
        goto out;
    }
    if (vkAllocateMemory(dev, &mai, NULL, &mem) != VK_SUCCESS) {
        fprintf(stderr, "[%s] vkAllocateMemory failed\n", label);
        goto out;
    }

    /*
     * Base bind at 2 MiB boundary inside sparse buffer, then unmap either:
     * - control: [0x100000, 0x1D0000) (stays inside first 2 MiB page)
     * - straddle: [0x150000, 0x220000) (0xD0000 bytes crossing 0x200000 = 2 MiB)
     */
    VkDeviceSize base_va = 2ULL * 1024 * 1024;
    VkDeviceSize unmap_off = straddle_2mib ? (base_va + 0x150000ULL)
                                           : (base_va + 0x100000ULL);
    VkDeviceSize unmap_len = 0xD0000ULL;

    VkResult r = bind_range(queue, buf, base_va, phys_size, mem, 0);
    printf("[%s] map [0x%llx..0x%llx) -> %d\n", label,
           (unsigned long long)base_va,
           (unsigned long long)(base_va + phys_size), r);

    r = bind_range(queue, buf, unmap_off, unmap_len, VK_NULL_HANDLE, 0);
    printf("[%s] unmap [0x%llx..0x%llx) -> %d\n", label,
           (unsigned long long)unmap_off,
           (unsigned long long)(unmap_off + unmap_len), r);

    r = bind_range(queue, buf, unmap_off, unmap_len, mem,
                   unmap_off - base_va);
    printf("[%s] remap [0x%llx..0x%llx) -> %d\n", label,
           (unsigned long long)unmap_off,
           (unsigned long long)(unmap_off + unmap_len), r);

    VkDeviceSize next_off = unmap_off + unmap_len;
    r = bind_range(queue, buf, next_off, unmap_len, VK_NULL_HANDLE, 0);
    printf("[%s] unmap2 [0x%llx..0x%llx) -> %d\n", label,
           (unsigned long long)next_off,
           (unsigned long long)(next_off + unmap_len), r);

    r = bind_range(queue, buf, base_va, phys_size, VK_NULL_HANDLE, 0);
    printf("[%s] full unmap -> %d\n", label, r);

out:
    if (buf != VK_NULL_HANDLE)
        vkDestroyBuffer(dev, buf, NULL);
    if (mem != VK_NULL_HANDLE)
        vkFreeMemory(dev, mem, NULL);
}

int main(void)
{
    int rc = 1;
    VkInstance inst = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "nvrm_sparse_repro",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    CHECK_VK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t gpu_count = 0;
    CHECK_VK(vkEnumeratePhysicalDevices(inst, &gpu_count, NULL));
    if (gpu_count == 0) {
        fprintf(stderr, "No Vulkan physical devices\n");
        goto cleanup;
    }
    VkPhysicalDevice gpus[8];
    if (gpu_count > 8)
        gpu_count = 8;
    CHECK_VK(vkEnumeratePhysicalDevices(inst, &gpu_count, gpus));

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t qfam = UINT32_MAX;
    for (uint32_t i = 0; i < gpu_count; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpus[i], &props);
        if (props.vendorID != 0x10de)
            continue;
        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qcount, NULL);
        VkQueueFamilyProperties qprops[16];
        if (qcount > 16)
            qcount = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qcount, qprops);
        for (uint32_t q = 0; q < qcount; q++) {
            if (qprops[q].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) {
                phys = gpus[i];
                qfam = q;
                printf("Using GPU: %s (queue family %u)\n", props.deviceName, q);
                break;
            }
        }
        if (phys != VK_NULL_HANDLE)
            break;
    }
    if (phys == VK_NULL_HANDLE) {
        fprintf(stderr, "No NVIDIA GPU with SPARSE_BINDING queue found\n");
        goto cleanup;
    }

    VkPhysicalDeviceFeatures avail_feats;
    vkGetPhysicalDeviceFeatures(phys, &avail_feats);
    VkPhysicalDeviceFeatures req_feats = {
        .sparseBinding = avail_feats.sparseBinding,
        .sparseResidencyBuffer = avail_feats.sparseResidencyBuffer,
    };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qfam,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .pEnabledFeatures = &req_feats,
    };
    CHECK_VK(vkCreateDevice(phys, &dci, NULL, &dev));

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    VkPhysicalDeviceMemoryProperties mprops;
    vkGetPhysicalDeviceMemoryProperties(phys, &mprops);
    VkBufferCreateInfo probe = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT,
        .size = 8ULL * 1024 * 1024,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    VkBuffer pbuf = VK_NULL_HANDLE;
    CHECK_VK(vkCreateBuffer(dev, &probe, NULL, &pbuf));
    VkMemoryRequirements preqs;
    vkGetBufferMemoryRequirements(dev, pbuf, &preqs);
    vkDestroyBuffer(dev, pbuf, NULL);

    uint32_t mtype = find_mem_type(&mprops, preqs.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mtype == UINT32_MAX) {
        fprintf(stderr, "No DEVICE_LOCAL memory type for sparse buffer\n");
        goto cleanup;
    }

    run_case("sparse_control_64k", queue, dev, mtype, 8ULL * 1024 * 1024,
             VK_BUFFER_CREATE_SPARSE_BINDING_BIT, 0);
    run_case("sparse_straddle_2mib", queue, dev, mtype, 8ULL * 1024 * 1024,
             VK_BUFFER_CREATE_SPARSE_BINDING_BIT, 1);
    if (req_feats.sparseResidencyBuffer) {
        run_case("residency_straddle_2mib", queue, dev, mtype,
                 8ULL * 1024 * 1024,
                 VK_BUFFER_CREATE_SPARSE_BINDING_BIT |
                     VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
                 1);
    }

    rc = 0;
cleanup:
    if (dev != VK_NULL_HANDLE)
        vkDeviceWaitIdle(dev);
    if (dev != VK_NULL_HANDLE)
        vkDestroyDevice(dev, NULL);
    if (inst != VK_NULL_HANDLE)
        vkDestroyInstance(inst, NULL);
    return rc;
}
