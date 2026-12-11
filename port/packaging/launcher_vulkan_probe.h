#ifndef PORT_PACKAGING_LAUNCHER_VULKAN_PROBE_H
#define PORT_PACKAGING_LAUNCHER_VULKAN_PROBE_H

/*
 * The Xenos shader pack ABI the launcher builds for this PC (shaderpack --xenos-abi): 5, whose shaders reach guest
 * memory by buffer device address, unless the GPU the game will use has no bufferDeviceAddress (the Vulkan 1.2 drivers
 * of older GPUs, e.g. AMD GCN1); then 7, which binds storage buffers instead (port/shaders/xenos_spirv_abi.h). The
 * device is picked as port/sdk/d3d/vulkan_backend.cpp select_physical_device does: `forced_device`
 * (HALO3_VULKAN_DEVICE), else the best type (discrete > integrated > virtual > CPU), the first of it. Without a loader
 * or a Vulkan 1.2 device: 5 (the game reports what is missing). HALO3_XENOS_ABI=5 / 7 overrides the probe (each
 * launcher reads it). Shared by launcher_windows.c and launcher_linux.c, which open the loader and pass its
 * vkGetInstanceProcAddr.
 */

#include <string.h>

#include "../sdk/d3d/vulkan_mini.h"
#include "../shaders/xenos_spirv_abi.h"

static uint32_t launcher_vulkan_type_rank(uint32_t type)
{
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
    default: return 0;
    }
}

static int launcher_vulkan_probe_abi(PFN_vkGetInstanceProcAddr get_proc, int forced_device)
{
    if (get_proc == 0)
        return XE_ABI_VERSION;
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)get_proc(0, "vkCreateInstance");
    if (create_instance == 0)
        return XE_ABI_VERSION;
    VkApplicationInfo application;
    memset(&application, 0, sizeof(application));
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.pApplicationName = "halo3-launcher";
    application.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo create;
    memset(&create, 0, sizeof(create));
    create.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create.pApplicationInfo = &application;
    VkInstance instance = 0;
    if (create_instance(&create, 0, &instance) != VK_SUCCESS)
        return XE_ABI_VERSION;
    PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)get_proc(instance, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)get_proc(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties properties =
        (PFN_vkGetPhysicalDeviceProperties)get_proc(instance, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceFeatures2 features =
        (PFN_vkGetPhysicalDeviceFeatures2)get_proc(instance, "vkGetPhysicalDeviceFeatures2");
    int abi = XE_ABI_VERSION;
    VkPhysicalDevice devices[16];
    uint32_t count = sizeof(devices) / sizeof(devices[0]);
    if (enumerate != 0 && properties != 0 && features != 0) {
        const VkResult result = enumerate(instance, &count, devices);
        int chosen = -1;
        uint32_t chosen_rank = 0;
        for (uint32_t i = 0; (result == VK_SUCCESS || result == VK_INCOMPLETE) && i < count; i++) {
            VkPhysicalDeviceProperties p;
            properties(devices[i], &p);
            if (p.apiVersion < VK_API_VERSION_1_2)
                continue;
            if ((int)i == forced_device) {
                chosen = (int)i;
                break;
            }
            const uint32_t rank = launcher_vulkan_type_rank(p.deviceType) + 1u;
            if (rank > chosen_rank) {
                chosen = (int)i;
                chosen_rank = rank;
            }
        }
        if (chosen >= 0) {
            VkPhysicalDeviceVulkan12Features vulkan12;
            memset(&vulkan12, 0, sizeof(vulkan12));
            vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            VkPhysicalDeviceFeatures2 query;
            memset(&query, 0, sizeof(query));
            query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            query.pNext = &vulkan12;
            features(devices[chosen], &query);
            if (!vulkan12.bufferDeviceAddress)
                abi = XE_ABI_VERSION_VIEWS;
        }
    }
    if (destroy != 0)
        destroy(instance, 0);
    return abi;
}

#endif /* PORT_PACKAGING_LAUNCHER_VULKAN_PROBE_H */
