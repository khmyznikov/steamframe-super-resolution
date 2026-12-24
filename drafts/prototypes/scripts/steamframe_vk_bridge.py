"""Probe Steam Frame VR rendering layers and test zero-copy Turnip Vulkan <-> CDSP dma-buf sharing."""

import argparse
import contextlib
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from scripts import steamframe_cdsp as cdsp

VK_SUCCESS = 0
VK_API_VERSION_1_1 = (1 << 22) | (1 << 12)
VK_QUEUE_COMPUTE_BIT = 0x00000002
VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT = 0x00000200
VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x00000020
VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x00000001
VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002
VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x00000004
VK_MEMORY_PROPERTY_HOST_CACHED_BIT = 0x00000008
VK_SHADER_STAGE_COMPUTE_BIT = 0x00000020
VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7
VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT = 0x00000002
VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT = 0x00000001
VK_PIPELINE_BIND_POINT_COMPUTE = 1
VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT = 0x00000800
VK_PIPELINE_STAGE_HOST_BIT = 0x00004000
VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x00010000
VK_ACCESS_SHADER_READ_BIT = 0x00000020
VK_ACCESS_SHADER_WRITE_BIT = 0x00000040
VK_ACCESS_HOST_READ_BIT = 0x00002000
VK_ACCESS_MEMORY_READ_BIT = 0x00008000
VK_ACCESS_MEMORY_WRITE_BIT = 0x00010000

STEAMVR_ROOT = Path("/opt/steamvr")
STEAMVR_LOGS = Path("/home/steamos/.local/share/Steam/logs")
VULKAN_EXPLICIT_LAYERS = Path("/usr/share/vulkan/explicit_layer.d")
VULKAN_IMPLICIT_LAYERS = Path("/usr/share/vulkan/implicit_layer.d")
OPENXR_DIRS = (Path("/etc/xdg/openxr/1"), Path("/usr/share/openxr/1"))


# --- ctypes Vulkan 1.1 + external_memory_dma_buf structures (64-bit LP64/LLP64) ---


class VkApplicationInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("pApplicationName", ctypes.c_char_p),
        ("applicationVersion", ctypes.c_uint32),
        ("pEngineName", ctypes.c_char_p),
        ("engineVersion", ctypes.c_uint32),
        ("apiVersion", ctypes.c_uint32),
    ]


class VkInstanceCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("pApplicationInfo", ctypes.POINTER(VkApplicationInfo)),
        ("enabledLayerCount", ctypes.c_uint32),
        ("ppEnabledLayerNames", ctypes.POINTER(ctypes.c_char_p)),
        ("enabledExtensionCount", ctypes.c_uint32),
        ("ppEnabledExtensionNames", ctypes.POINTER(ctypes.c_char_p)),
    ]


class VkQueueFamilyProperties(ctypes.Structure):
    _fields_ = [
        ("queueFlags", ctypes.c_uint32),
        ("queueCount", ctypes.c_uint32),
        ("timestampValidBits", ctypes.c_uint32),
        ("minImageTransferGranularity", ctypes.c_uint32 * 3),
    ]


class VkMemoryType(ctypes.Structure):
    _fields_ = [("propertyFlags", ctypes.c_uint32), ("heapIndex", ctypes.c_uint32)]


class VkMemoryHeap(ctypes.Structure):
    _fields_ = [("size", ctypes.c_uint64), ("flags", ctypes.c_uint32)]


class VkPhysicalDeviceMemoryProperties(ctypes.Structure):
    _fields_ = [
        ("memoryTypeCount", ctypes.c_uint32),
        ("memoryTypes", VkMemoryType * 32),
        ("memoryHeapCount", ctypes.c_uint32),
        ("memoryHeaps", VkMemoryHeap * 16),
    ]


class VkExtensionProperties(ctypes.Structure):
    _fields_ = [("extensionName", ctypes.c_char * 256), ("specVersion", ctypes.c_uint32)]


class VkDeviceQueueCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("queueFamilyIndex", ctypes.c_uint32),
        ("queueCount", ctypes.c_uint32),
        ("pQueuePriorities", ctypes.POINTER(ctypes.c_float)),
    ]


class VkDeviceCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("queueCreateInfoCount", ctypes.c_uint32),
        ("pQueueCreateInfos", ctypes.POINTER(VkDeviceQueueCreateInfo)),
        ("enabledLayerCount", ctypes.c_uint32),
        ("ppEnabledLayerNames", ctypes.POINTER(ctypes.c_char_p)),
        ("enabledExtensionCount", ctypes.c_uint32),
        ("ppEnabledExtensionNames", ctypes.POINTER(ctypes.c_char_p)),
        ("pEnabledFeatures", ctypes.c_void_p),
    ]


class VkExternalMemoryBufferCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("handleTypes", ctypes.c_uint32),
    ]


class VkBufferCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("size", ctypes.c_uint64),
        ("usage", ctypes.c_uint32),
        ("sharingMode", ctypes.c_uint32),
        ("queueFamilyIndexCount", ctypes.c_uint32),
        ("pQueueFamilyIndices", ctypes.c_void_p),
    ]


class VkMemoryRequirements(ctypes.Structure):
    _fields_ = [
        ("size", ctypes.c_uint64),
        ("alignment", ctypes.c_uint64),
        ("memoryTypeBits", ctypes.c_uint32),
    ]


class VkMemoryFdPropertiesKHR(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("memoryTypeBits", ctypes.c_uint32),
    ]


class VkImportMemoryFdInfoKHR(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("handleType", ctypes.c_uint32),
        ("fd", ctypes.c_int),
    ]


class VkMemoryAllocateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("allocationSize", ctypes.c_uint64),
        ("memoryTypeIndex", ctypes.c_uint32),
    ]


class VkMappedMemoryRange(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("memory", ctypes.c_uint64),
        ("offset", ctypes.c_uint64),
        ("size", ctypes.c_uint64),
    ]


class VkShaderModuleCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("codeSize", ctypes.c_size_t),
        ("pCode", ctypes.c_void_p),
    ]


class VkDescriptorSetLayoutBinding(ctypes.Structure):
    _fields_ = [
        ("binding", ctypes.c_uint32),
        ("descriptorType", ctypes.c_uint32),
        ("descriptorCount", ctypes.c_uint32),
        ("stageFlags", ctypes.c_uint32),
        ("pImmutableSamplers", ctypes.c_void_p),
    ]


class VkDescriptorSetLayoutCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("bindingCount", ctypes.c_uint32),
        ("pBindings", ctypes.POINTER(VkDescriptorSetLayoutBinding)),
    ]


class VkPipelineLayoutCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("setLayoutCount", ctypes.c_uint32),
        ("pSetLayouts", ctypes.POINTER(ctypes.c_uint64)),
        ("pushConstantRangeCount", ctypes.c_uint32),
        ("pPushConstantRanges", ctypes.c_void_p),
    ]


class VkPipelineShaderStageCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("stage", ctypes.c_uint32),
        ("module", ctypes.c_uint64),
        ("pName", ctypes.c_char_p),
        ("pSpecializationInfo", ctypes.c_void_p),
    ]


class VkComputePipelineCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("stage", VkPipelineShaderStageCreateInfo),
        ("layout", ctypes.c_uint64),
        ("basePipelineHandle", ctypes.c_uint64),
        ("basePipelineIndex", ctypes.c_int32),
    ]


class VkDescriptorPoolSize(ctypes.Structure):
    _fields_ = [("type", ctypes.c_uint32), ("descriptorCount", ctypes.c_uint32)]


class VkDescriptorPoolCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("maxSets", ctypes.c_uint32),
        ("poolSizeCount", ctypes.c_uint32),
        ("pPoolSizes", ctypes.POINTER(VkDescriptorPoolSize)),
    ]


class VkDescriptorSetAllocateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("descriptorPool", ctypes.c_uint64),
        ("descriptorSetCount", ctypes.c_uint32),
        ("pSetLayouts", ctypes.POINTER(ctypes.c_uint64)),
    ]


class VkDescriptorBufferInfo(ctypes.Structure):
    _fields_ = [
        ("buffer", ctypes.c_uint64),
        ("offset", ctypes.c_uint64),
        ("range", ctypes.c_uint64),
    ]


class VkWriteDescriptorSet(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("dstSet", ctypes.c_uint64),
        ("dstBinding", ctypes.c_uint32),
        ("dstArrayElement", ctypes.c_uint32),
        ("descriptorCount", ctypes.c_uint32),
        ("descriptorType", ctypes.c_uint32),
        ("pImageInfo", ctypes.c_void_p),
        ("pBufferInfo", ctypes.POINTER(VkDescriptorBufferInfo)),
        ("pTexelBufferView", ctypes.c_void_p),
    ]


class VkCommandPoolCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("queueFamilyIndex", ctypes.c_uint32),
    ]


class VkCommandBufferAllocateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("commandPool", ctypes.c_uint64),
        ("level", ctypes.c_uint32),
        ("commandBufferCount", ctypes.c_uint32),
    ]


class VkCommandBufferBeginInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_uint32),
        ("pInheritanceInfo", ctypes.c_void_p),
    ]


class VkMemoryBarrier(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("srcAccessMask", ctypes.c_uint32),
        ("dstAccessMask", ctypes.c_uint32),
    ]


class VkSubmitInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("waitSemaphoreCount", ctypes.c_uint32),
        ("pWaitSemaphores", ctypes.c_void_p),
        ("pWaitDstStageMask", ctypes.c_void_p),
        ("commandBufferCount", ctypes.c_uint32),
        ("pCommandBuffers", ctypes.POINTER(ctypes.c_void_p)),
        ("signalSemaphoreCount", ctypes.c_uint32),
        ("pSignalSemaphores", ctypes.c_void_p),
    ]


def _vk_check(code, op):
    if code != VK_SUCCESS:
        raise RuntimeError(f"{op} failed with VkResult={code}")


def _flag_names(flags):
    names = []
    for bit, label in (
        (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "DEVICE_LOCAL"),
        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "HOST_VISIBLE"),
        (VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "HOST_COHERENT"),
        (VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "HOST_CACHED"),
    ):
        if flags & bit:
            names.append(label)
    return names


# --- Gate 4: Read-only Steam Frame VR / Gamescope rendering pipeline inspection ---


def _layer_names(directory):
    if not directory.is_dir():
        return []
    found = []
    for item in sorted(directory.glob("*.json")):
        try:
            payload = json.loads(item.read_text(encoding="utf-8", errors="replace"))
            layer = payload.get("layer", {})
            if isinstance(layer, dict) and layer.get("name"):
                found.append(layer["name"])
        except (OSError, ValueError):
            continue
    return found


def _parse_vrcompositor_log(log_path):
    info = {"display_modes": [], "recommended_per_eye": None, "app_render_target": None}
    if not log_path.is_file():
        return info
    try:
        text = log_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return info
    modes = []
    for match in re.finditer(r"-\s*\d+:\s*(\d+x\d+@[\d.]+Hz)", text):
        if match.group(1) not in modes:
            modes.append(match.group(1))
    info["display_modes"] = modes
    rec = re.findall(r"HMD driver recommended:\s*(\d+x\d+\s+[\d.]+Hz)", text)
    if rec:
        info["recommended_per_eye"] = rec[-1]
    app_rt = re.findall(r"GetRecommendedRenderTargetSize for current app:\s*(\d+x\d+)", text)
    if app_rt:
        info["app_render_target"] = app_rt[-1]
    return info


def inspect_vr_pipeline(
    *,
    steamvr_root=STEAMVR_ROOT,
    logs_dir=STEAMVR_LOGS,
    explicit_dir=VULKAN_EXPLICIT_LAYERS,
    implicit_dir=VULKAN_IMPLICIT_LAYERS,
    openxr_dirs=OPENXR_DIRS,
):
    manifests = sorted(p.name for p in steamvr_root.glob("steamxr_*.json")) if steamvr_root.is_dir() else []
    openxr_layers = []
    for directory in openxr_dirs:
        api_dir = directory / "api_layers"
        if api_dir.is_dir():
            openxr_layers.extend(sorted(p.name for p in api_dir.glob("*.json")))
    compositor = _parse_vrcompositor_log(logs_dir / "vrcompositor.txt")
    return {
        "steamxr_manifests": manifests,
        "vulkan_explicit_layers": _layer_names(explicit_dir),
        "vulkan_implicit_layers": _layer_names(implicit_dir),
        "openxr_api_layers": openxr_layers,
        "compositor": compositor,
        "integration_paths": {
            "flatscreen_vr_theater": (
                "gamescope --backend openvr swapchain (VkSwapchainKHR -> 1080p overlay); "
                "compatible with Vela VkLayer_VELA_npusr swapchain interception"
            ),
            "stereo_6dof_vr": (
                "OpenXR (xrEndFrame) / OpenVR (IVRCompositor::Submit) pre-compositor eye buffers; "
                "must run per-eye before vrcompositor lens warp & reprojection"
            ),
        },
    }


# --- Gate 3: Live Adreno 750 Turnip Vulkan <-> CDSP zero-copy dma-buf round-trip ---


WRITE_GLSL = """#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) writeonly buffer OutBuf { uint words[]; } outBuf;
void main() {
    uint idx = gl_GlobalInvocationID.x;
    // Pack two FP16 values into each 32-bit word: (1.0, 1.5) or (0.5, 2.0) alternating
    outBuf.words[idx] = ((idx & 1u) == 0u) ? 0x3e003c00u : 0x40003800u;
}
"""

READ_GLSL = """#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) readonly buffer DspOut { uint words[]; } dspOut;
layout(set = 0, binding = 1) writeonly buffer VerifyOut { uint words[]; } verifyOut;
void main() {
    uint idx = gl_GlobalInvocationID.x;
    // XOR with deterministic tag on the GPU so CPU readback of VerifyOut proves GPU read DspOut
    verifyOut.words[idx] = dspOut.words[idx] ^ 0xa5a55a5au;
}
"""


def _compile_glsl_to_spv(source, scratch):
    glslc = shutil.which("glslc")
    if glslc is None:
        raise ValueError("glslc not found on target; install shaderc/glslc to compile probe shaders")
    src = scratch / "shader.comp"
    spv = scratch / "shader.spv"
    src.write_text(source, encoding="utf-8")
    subprocess.run([glslc, "-fshader-stage=compute", str(src), "-o", str(spv)], check=True)
    return spv.read_bytes()


def run_zerocopy_bridge(*, repeats=25):
    if repeats < 1 or repeats > 500:
        raise ValueError("repeats must be in 1..500")
    cdsp.ensure_upstream_paths()
    import numpy as np
    from framenpu_cdsp import _mercury_common as C
    from framenpu_cdsp import mercury_device as D
    from framenpu_cdsp.profile import PROFILE

    with tempfile.TemporaryDirectory(prefix="sf-vk-spv-") as spv_tmp:
        spv_dir = Path(spv_tmp)
        write_spv = _compile_glsl_to_spv(WRITE_GLSL, spv_dir)
        read_spv = _compile_glsl_to_spv(READ_GLSL, spv_dir)

    vk = ctypes.CDLL("libvulkan.so.1")
    vk.vkGetInstanceProcAddr.restype = ctypes.c_void_p
    vk.vkGetInstanceProcAddr.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    vk.vkGetDeviceProcAddr.restype = ctypes.c_void_p
    vk.vkGetDeviceProcAddr.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    vk.vkBindBufferMemory.argtypes = [
        ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64
    ]
    vk.vkMapMemory.argtypes = [
        ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint32, ctypes.POINTER(ctypes.c_void_p)
    ]
    vk.vkCmdBindDescriptorSets.argtypes = [
        ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint64, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_uint64), ctypes.c_uint32, ctypes.c_void_p,
    ]
    vk.vkCmdPipelineBarrier.argtypes = [
        ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.c_uint32, ctypes.POINTER(VkMemoryBarrier),
        ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p,
    ]

    app_info = VkApplicationInfo(
        sType=0,
        pApplicationName=b"sf-vk-cdsp-bridge",
        applicationVersion=1,
        pEngineName=b"sf",
        engineVersion=1,
        apiVersion=VK_API_VERSION_1_1,
    )
    inst_ext = (ctypes.c_char_p * 1)(b"VK_KHR_external_memory_capabilities")
    inst_ci = VkInstanceCreateInfo(
        sType=1,
        pApplicationInfo=ctypes.pointer(app_info),
        enabledExtensionCount=1,
        ppEnabledExtensionNames=inst_ext,
    )
    instance = ctypes.c_void_p()
    _vk_check(vk.vkCreateInstance(ctypes.byref(inst_ci), None, ctypes.byref(instance)), "vkCreateInstance")

    device = ctypes.c_void_p()
    imported_mem = ctypes.c_uint64()
    verify_mem = ctypes.c_uint64()
    buf_in = ctypes.c_uint64()
    buf_out = ctypes.c_uint64()
    buf_verify = ctypes.c_uint64()
    mod_w = ctypes.c_uint64()
    mod_r = ctypes.c_uint64()
    dsl_w = ctypes.c_uint64()
    dsl_r = ctypes.c_uint64()
    pl_w = ctypes.c_uint64()
    pl_r = ctypes.c_uint64()
    pipe_w = ctypes.c_uint64()
    pipe_r = ctypes.c_uint64()
    dpool = ctypes.c_uint64()
    cpool = ctypes.c_uint64()

    try:
        gpu_count = ctypes.c_uint32(0)
        _vk_check(vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(gpu_count), None), "enumGPUs")
        if gpu_count.value == 0:
            raise RuntimeError("no Vulkan physical devices found")
        gpus = (ctypes.c_void_p * gpu_count.value)()
        _vk_check(vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(gpu_count), gpus), "enumGPUs2")
        phys = ctypes.c_void_p(gpus[0])

        # Verify required external dma-buf extensions on GPU0.
        ext_count = ctypes.c_uint32(0)
        _vk_check(
            vk.vkEnumerateDeviceExtensionProperties(phys, None, ctypes.byref(ext_count), None),
            "enumExts",
        )
        exts = (VkExtensionProperties * ext_count.value)()
        _vk_check(
            vk.vkEnumerateDeviceExtensionProperties(phys, None, ctypes.byref(ext_count), exts),
            "enumExts2",
        )
        available = {bytes(e.extensionName).decode("ascii", errors="ignore") for e in exts}
        required_exts = (
            "VK_KHR_external_memory",
            "VK_KHR_external_memory_fd",
            "VK_EXT_external_memory_dma_buf",
        )
        missing = [name for name in required_exts if name not in available]
        if missing:
            raise RuntimeError(f"Vulkan device lacks required extensions: {missing}")

        qf_count = ctypes.c_uint32(0)
        vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, ctypes.byref(qf_count), None)
        qfs = (VkQueueFamilyProperties * qf_count.value)()
        vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, ctypes.byref(qf_count), qfs)
        compute_qf = next(
            (idx for idx in range(qf_count.value) if qfs[idx].queueFlags & VK_QUEUE_COMPUTE_BIT),
            None,
        )
        if compute_qf is None:
            raise RuntimeError("no Vulkan compute queue family found")

        mem_props = VkPhysicalDeviceMemoryProperties()
        vk.vkGetPhysicalDeviceMemoryProperties(phys, ctypes.byref(mem_props))

        prio = ctypes.c_float(1.0)
        q_ci = VkDeviceQueueCreateInfo(
            sType=2, queueFamilyIndex=compute_qf, queueCount=1, pQueuePriorities=ctypes.pointer(prio)
        )
        dev_exts = (ctypes.c_char_p * len(required_exts))(*(e.encode("ascii") for e in required_exts))
        dev_ci = VkDeviceCreateInfo(
            sType=3,
            queueCreateInfoCount=1,
            pQueueCreateInfos=ctypes.pointer(q_ci),
            enabledExtensionCount=len(required_exts),
            ppEnabledExtensionNames=dev_exts,
        )
        _vk_check(vk.vkCreateDevice(phys, ctypes.byref(dev_ci), None, ctypes.byref(device)), "vkCreateDevice")

        queue = ctypes.c_void_p()
        vk.vkGetDeviceQueue(device, compute_qf, 0, ctypes.byref(queue))

        fn_addr = vk.vkGetDeviceProcAddr(device, b"vkGetMemoryFdPropertiesKHR")
        if not fn_addr:
            raise RuntimeError("vkGetMemoryFdPropertiesKHR unavailable")
        get_fd_props = ctypes.CFUNCTYPE(
            ctypes.c_int32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_int,
            ctypes.POINTER(VkMemoryFdPropertiesKHR),
        )(fn_addr)

        # Build a minimal 1-op HMX 1x1 2.0x scale + 0.25 bias plan on a 16x16 Grid (cpi=16, cpo=16).
        loader, image, features = D.open_image(D.BUNDLED_JOBS)
        grid = C.Grid(16, 16)
        cpi = cpo = 16
        tensor_bytes = cpi * grid.nbin * 128  # 16 * 11 * 128 = 22,528 B (< 64 KiB)
        eye32 = np.eye(32, dtype=np.float16) * np.float16(2.0)
        bias32 = np.full(32, 0.25, dtype=np.float32)
        param_img = (
            C.pack(eye32).tobytes()
            + C._packed_pairs(bias32, cpo)
            + grid.mask_bytes()[: grid.nj * 128]
        )
        param_img += bytes(-len(param_img) % 2048)
        npar = len(param_img) // 128

        table_at = C.WIN_LO
        par_at = C.WIN_LO + 0x1000
        # 64 KiB aligned offsets inside WIN_LO..WIN_HI so Turnip VkBuffer alignment is satisfied.
        in_at = C.WIN_LO + 0x10000
        out_at = C.WIN_LO + 0x20000
        rows = [
            C._words(C.KIND["load"], 0, 0, 0, 0, 0, 0, 0, 0, in_at, cpi * grid.nbin, 0, 0, 0, 16),
            C._words(
                C.KIND["pw"], cpi, cpo, 1, 0,
                grid.nbin, grid.blk0, grid.nj, grid.ws,
                par_at, npar, 16, 16 + cpi * grid.nbin, 0, C.RES_LO,
                0, 0, 0, 0, 0, 0, 1024,
            ),
            C._words(
                C.KIND["store"], 0, 0, 0, 0, 0, 0, 0, 0,
                out_at, cpo * grid.nbin, 0, 0, 0, 16 + cpi * grid.nbin,
            ),
        ]
        job = C.Job("rs", first=0, end=len(rows), ops=["bridge_pw"], stores=["out"])
        low_plan = C.Plan(
            mode="merged",
            jobs=[job],
            table=b"".join(rows),
            table_at=table_at,
            fixed={par_at: param_img},
            where={"in": in_at, "out": out_at},
            end=out_at + 0x10000,
            ops=["bridge_pw"],
            shape_of={"in": (32, 16, 16), "out": (32, 16, 16)},
            max_crops=1,
            crop_stride=0,
        )
        slot_model = SimpleNamespace(
            plan=SimpleNamespace(plan=low_plan),
            slot=0,
            tag=(1, 2, 3, 4),
            crop_ms=0.0,
        )

        lease = D.MercuryLease(loader, image, features, [slot_model], resident=True)
        with contextlib.closing(lease):
            lease.open()
            raw_dmabuf_fd = lease.device._transport.fds[1]
            fd_link = os.readlink(f"/proc/self/fd/{raw_dmabuf_fd}")
            fd_info = Path(f"/proc/self/fdinfo/{raw_dmabuf_fd}").read_text(encoding="utf-8")
            exp_match = re.search(r"exp_name:\s*(\S+)", fd_info)
            exporter = exp_match.group(1) if exp_match else "unknown"

            fd_props = VkMemoryFdPropertiesKHR(sType=1000074004)
            _vk_check(
                get_fd_props(
                    device,
                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                    raw_dmabuf_fd,
                    ctypes.byref(fd_props),
                ),
                "vkGetMemoryFdPropertiesKHR",
            )

            ext_buf_info = VkExternalMemoryBufferCreateInfo(
                sType=1000072001, handleTypes=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
            )
            buf_ci = VkBufferCreateInfo(
                sType=12,
                pNext=ctypes.cast(ctypes.pointer(ext_buf_info), ctypes.c_void_p),
                size=0x10000,
                usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                sharingMode=0,
            )
            _vk_check(vk.vkCreateBuffer(device, ctypes.byref(buf_ci), None, ctypes.byref(buf_in)), "createBufIn")
            _vk_check(vk.vkCreateBuffer(device, ctypes.byref(buf_ci), None, ctypes.byref(buf_out)), "createBufOut")

            reqs = VkMemoryRequirements()
            vk.vkGetBufferMemoryRequirements(device, buf_in, ctypes.byref(reqs))
            eligible_bits = fd_props.memoryTypeBits & reqs.memoryTypeBits
            if not eligible_bits:
                raise RuntimeError("no compatible Vulkan memory type for @dsp_service dma-buf")
            if (in_at % reqs.alignment) or (out_at % reqs.alignment):
                raise RuntimeError(f"window offsets not aligned to {reqs.alignment}")

            chosen_type = next(
                (
                    i
                    for i in range(mem_props.memoryTypeCount)
                    if (eligible_bits & (1 << i))
                    and (mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                ),
                next(i for i in range(mem_props.memoryTypeCount) if eligible_bits & (1 << i)),
            )
            chosen_flags = mem_props.memoryTypes[chosen_type].propertyFlags

            dup_fd = os.dup(raw_dmabuf_fd)
            imp_info = VkImportMemoryFdInfoKHR(
                sType=1000074000,
                handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                fd=dup_fd,
            )
            alloc_info = VkMemoryAllocateInfo(
                sType=5,
                pNext=ctypes.cast(ctypes.pointer(imp_info), ctypes.c_void_p),
                allocationSize=PROFILE.size,
                memoryTypeIndex=chosen_type,
            )
            rc = vk.vkAllocateMemory(device, ctypes.byref(alloc_info), None, ctypes.byref(imported_mem))
            if rc != VK_SUCCESS:
                os.close(dup_fd)
                _vk_check(rc, "vkAllocateMemory(import dma-buf)")

            _vk_check(vk.vkBindBufferMemory(device, buf_in, imported_mem, in_at), "bindBufIn")
            _vk_check(vk.vkBindBufferMemory(device, buf_out, imported_mem, out_at), "bindBufOut")

            # Private host-visible verify buffer (NOT aliasing @dsp_service memory).
            vbuf_ci = VkBufferCreateInfo(
                sType=12, size=0x10000, usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, sharingMode=0
            )
            _vk_check(
                vk.vkCreateBuffer(device, ctypes.byref(vbuf_ci), None, ctypes.byref(buf_verify)),
                "createBufVerify",
            )
            vreqs = VkMemoryRequirements()
            vk.vkGetBufferMemoryRequirements(device, buf_verify, ctypes.byref(vreqs))
            vtype = next(
                i
                for i in range(mem_props.memoryTypeCount)
                if (vreqs.memoryTypeBits & (1 << i))
                and (
                    mem_props.memoryTypes[i].propertyFlags
                    & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                )
                == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            )
            valloc = VkMemoryAllocateInfo(sType=5, allocationSize=vreqs.size, memoryTypeIndex=vtype)
            _vk_check(
                vk.vkAllocateMemory(device, ctypes.byref(valloc), None, ctypes.byref(verify_mem)),
                "allocVerify",
            )
            _vk_check(vk.vkBindBufferMemory(device, buf_verify, verify_mem, 0), "bindVerify")

            # Build compute pipelines for GPU write (into 0x1A50000) and GPU read (from 0x1A60000).
            w_buf = ctypes.create_string_buffer(write_spv, len(write_spv))
            r_buf = ctypes.create_string_buffer(read_spv, len(read_spv))
            sm_w = VkShaderModuleCreateInfo(
                sType=16, codeSize=len(write_spv), pCode=ctypes.cast(w_buf, ctypes.c_void_p)
            )
            sm_r = VkShaderModuleCreateInfo(
                sType=16, codeSize=len(read_spv), pCode=ctypes.cast(r_buf, ctypes.c_void_p)
            )
            _vk_check(vk.vkCreateShaderModule(device, ctypes.byref(sm_w), None, ctypes.byref(mod_w)), "smW")
            _vk_check(vk.vkCreateShaderModule(device, ctypes.byref(sm_r), None, ctypes.byref(mod_r)), "smR")

            b0 = VkDescriptorSetLayoutBinding(
                binding=0,
                descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                descriptorCount=1,
                stageFlags=VK_SHADER_STAGE_COMPUTE_BIT,
            )
            b01 = (VkDescriptorSetLayoutBinding * 2)(
                b0,
                VkDescriptorSetLayoutBinding(
                    binding=1,
                    descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    descriptorCount=1,
                    stageFlags=VK_SHADER_STAGE_COMPUTE_BIT,
                ),
            )
            dsl_w_ci = VkDescriptorSetLayoutCreateInfo(sType=32, bindingCount=1, pBindings=ctypes.pointer(b0))
            dsl_r_ci = VkDescriptorSetLayoutCreateInfo(sType=32, bindingCount=2, pBindings=b01)
            _vk_check(vk.vkCreateDescriptorSetLayout(device, ctypes.byref(dsl_w_ci), None, ctypes.byref(dsl_w)), "dslW")
            _vk_check(vk.vkCreateDescriptorSetLayout(device, ctypes.byref(dsl_r_ci), None, ctypes.byref(dsl_r)), "dslR")

            pl_w_ci = VkPipelineLayoutCreateInfo(sType=30, setLayoutCount=1, pSetLayouts=ctypes.pointer(dsl_w))
            pl_r_ci = VkPipelineLayoutCreateInfo(sType=30, setLayoutCount=1, pSetLayouts=ctypes.pointer(dsl_r))
            _vk_check(vk.vkCreatePipelineLayout(device, ctypes.byref(pl_w_ci), None, ctypes.byref(pl_w)), "plW")
            _vk_check(vk.vkCreatePipelineLayout(device, ctypes.byref(pl_r_ci), None, ctypes.byref(pl_r)), "plR")

            cp_w = VkComputePipelineCreateInfo(
                sType=29,
                stage=VkPipelineShaderStageCreateInfo(
                    sType=18, stage=VK_SHADER_STAGE_COMPUTE_BIT, module=mod_w.value, pName=b"main"
                ),
                layout=pl_w.value,
            )
            cp_r = VkComputePipelineCreateInfo(
                sType=29,
                stage=VkPipelineShaderStageCreateInfo(
                    sType=18, stage=VK_SHADER_STAGE_COMPUTE_BIT, module=mod_r.value, pName=b"main"
                ),
                layout=pl_r.value,
            )
            _vk_check(
                vk.vkCreateComputePipelines(device, ctypes.c_uint64(0), 1, ctypes.byref(cp_w), None, ctypes.byref(pipe_w)),
                "pipeW",
            )
            _vk_check(
                vk.vkCreateComputePipelines(device, ctypes.c_uint64(0), 1, ctypes.byref(cp_r), None, ctypes.byref(pipe_r)),
                "pipeR",
            )

            psize = VkDescriptorPoolSize(type=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, descriptorCount=3)
            dp_ci = VkDescriptorPoolCreateInfo(
                sType=33, maxSets=2, poolSizeCount=1, pPoolSizes=ctypes.pointer(psize)
            )
            _vk_check(vk.vkCreateDescriptorPool(device, ctypes.byref(dp_ci), None, ctypes.byref(dpool)), "dpool")

            layouts_arr = (ctypes.c_uint64 * 2)(dsl_w.value, dsl_r.value)
            dsets = (ctypes.c_uint64 * 2)()
            ds_ai = VkDescriptorSetAllocateInfo(
                sType=34, descriptorPool=dpool.value, descriptorSetCount=2, pSetLayouts=layouts_arr
            )
            _vk_check(vk.vkAllocateDescriptorSets(device, ctypes.byref(ds_ai), dsets), "allocDS")

            db_in = VkDescriptorBufferInfo(buffer=buf_in.value, offset=0, range=tensor_bytes)
            db_out = VkDescriptorBufferInfo(buffer=buf_out.value, offset=0, range=tensor_bytes)
            db_ver = VkDescriptorBufferInfo(buffer=buf_verify.value, offset=0, range=tensor_bytes)
            writes = (VkWriteDescriptorSet * 3)(
                VkWriteDescriptorSet(
                    sType=35,
                    dstSet=dsets[0],
                    dstBinding=0,
                    descriptorCount=1,
                    descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    pBufferInfo=ctypes.pointer(db_in),
                ),
                VkWriteDescriptorSet(
                    sType=35,
                    dstSet=dsets[1],
                    dstBinding=0,
                    descriptorCount=1,
                    descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    pBufferInfo=ctypes.pointer(db_out),
                ),
                VkWriteDescriptorSet(
                    sType=35,
                    dstSet=dsets[1],
                    dstBinding=1,
                    descriptorCount=1,
                    descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    pBufferInfo=ctypes.pointer(db_ver),
                ),
            )
            vk.vkUpdateDescriptorSets(device, 3, writes, 0, None)

            cp_ci = VkCommandPoolCreateInfo(
                sType=39,
                flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                queueFamilyIndex=compute_qf,
            )
            _vk_check(vk.vkCreateCommandPool(device, ctypes.byref(cp_ci), None, ctypes.byref(cpool)), "cpool")
            cmd = ctypes.c_void_p()
            cb_ai = VkCommandBufferAllocateInfo(
                sType=40, commandPool=cpool.value, level=0, commandBufferCount=1
            )
            _vk_check(vk.vkAllocateCommandBuffers(device, ctypes.byref(cb_ai), ctypes.byref(cmd)), "allocCB")

            nwords = tensor_bytes // 4
            groups = (nwords + 63) // 64

            def submit_gpu(pipeline, pl, dset):
                t0 = time.monotonic_ns()
                vk.vkResetCommandBuffer(cmd, 0)
                begin = VkCommandBufferBeginInfo(sType=42, flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)
                _vk_check(vk.vkBeginCommandBuffer(cmd, ctypes.byref(begin)), "beginCB")
                vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctypes.c_uint64(pipeline))
                ds_val = ctypes.c_uint64(dset)
                vk.vkCmdBindDescriptorSets(
                    cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctypes.c_uint64(pl), 0, 1, ctypes.byref(ds_val), 0, None
                )
                vk.vkCmdDispatch(cmd, groups, 1, 1)
                mb = VkMemoryBarrier(
                    sType=46,
                    srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    dstAccessMask=VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                )
                vk.vkCmdPipelineBarrier(
                    cmd,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    0,
                    1,
                    ctypes.byref(mb),
                    0,
                    None,
                    0,
                    None,
                )
                _vk_check(vk.vkEndCommandBuffer(cmd), "endCB")
                sub = VkSubmitInfo(sType=4, commandBufferCount=1, pCommandBuffers=ctypes.pointer(cmd))
                _vk_check(vk.vkQueueSubmit(queue, 1, ctypes.byref(sub), ctypes.c_uint64(0)), "submit")
                _vk_check(vk.vkQueueWaitIdle(queue), "waitIdle")
                return (time.monotonic_ns() - t0) / 1e3

            gpu_write_us = []
            cdsp_us = []
            gpu_read_us = []

            class _ZeroCopyStager:
                def __init__(self, audit=False):
                    self.audit = audit
                    self.dsp_sample = b""

                def stage(self, _mem):
                    # Zero CPU writes to _mem: Adreno 750 writes directly to imported dma-buf!
                    gpu_write_us.append(submit_gpu(pipe_w.value, pl_w.value, dsets[0]))

                def read(self, get, _idx):
                    # Zero CPU reads on timed passes: Adreno 750 reads directly from imported dma-buf!
                    gpu_read_us.append(submit_gpu(pipe_r.value, pl_r.value, dsets[1]))
                    if self.audit:
                        self.dsp_sample = get(out_at, tensor_bytes)
                    return True

            last_stager = None
            total_iters = repeats + 2
            for idx_iter in range(total_iters):
                last_stager = _ZeroCopyStager(audit=(idx_iter == total_iters - 1))
                req = SimpleNamespace(
                    sl=slot_model,
                    count=1,
                    staged=last_stager,
                    timing=None,
                    marks={},
                    restart=lambda: None,
                    mark=lambda _n: None,
                )
                t_dsp = time.monotonic_ns()
                lease.run_frame([req])
                cdsp_us.append((time.monotonic_ns() - t_dsp) / 1e3)
            lease.idle()

            # Map only private verify_mem (NOT @dsp_service) to verify exact GPU->CDSP->GPU math!
            mapped_ptr = ctypes.c_void_p()
            _vk_check(
                vk.vkMapMemory(device, verify_mem, 0, tensor_bytes, 0, ctypes.byref(mapped_ptr)),
                "mapVerify",
            )
            raw_verify = ctypes.string_at(mapped_ptr.value, tensor_bytes)
            vk.vkUnmapMemory(device, verify_mem)

            actual_u32 = np.frombuffer(raw_verify, dtype="<u4") ^ np.uint32(0xA5A55A5A)
            dsp_u32 = np.frombuffer(last_stager.dsp_sample, dtype="<u4")
            bit_exact_coherency = bool(np.array_equal(actual_u32, dsp_u32))
            decoded, stray = grid.from_bytes(actual_u32.tobytes(), 32)
            if not bit_exact_coherency or stray or not np.isfinite(decoded).all():
                raise RuntimeError(
                    f"zero-copy round-trip coherency failure (bit_exact={bit_exact_coherency}, stray={stray})"
                )

            # Expected: input word idx = g.word(y, x); even words held (1.0, 1.5), odd held (0.5, 2.0).
            # HMX 1x1 multiplied by 2.0 and QFloat16-added 0.25 -> (2.25, 3.25) / (1.25, 4.25) within 1 QFloat16 ULP.
            idx_map, _ = C._grid_index(grid.w, grid.h)
            even_mask = (idx_map % 2 == 0).reshape(16, 16)
            expected = np.empty((32, 16, 16), dtype=np.float64)
            expected[0::2] = np.where(even_mask, 2.25, 1.25)
            expected[1::2] = np.where(even_mask, 3.25, 4.25)
            max_err = float(np.max(np.abs(decoded - expected)))
            if max_err > 0.005:
                raise RuntimeError(f"zero-copy GPU->CDSP->GPU numerical mismatch: max_err={max_err}")

            gw = sorted(gpu_write_us[2:])
            gr = sorted(gpu_read_us[2:])
            cd = sorted(cdsp_us[2:])
            mid = len(gw) // 2
            return {
                "zerocopy_import": "PASS",
                "dmabuf_link": fd_link,
                "dmabuf_exporter": exporter,
                "dmabuf_bytes": PROFILE.size,
                "vulkan_memory_type_bits": fd_props.memoryTypeBits,
                "selected_memory_type": chosen_type,
                "selected_memory_flags": _flag_names(chosen_flags),
                "buffer_alignment_bytes": int(reqs.alignment),
                "cpu_memcpy_bytes": 0,
                "gpu_cdsp_bit_exact_coherency": bit_exact_coherency,
                "roundtrip_max_abs_error": round(max_err, 6),
                "repeats": repeats,
                "gpu_write_us_median": round(gw[mid], 1),
                "gpu_read_us_median": round(gr[mid], 1),
                "end_to_end_roundtrip_us_median": round(cd[mid], 1),
            }
    finally:
        if device.value:
            vk.vkDeviceWaitIdle(device)
            for fn, handle in (
                (vk.vkDestroyCommandPool, cpool),
                (vk.vkDestroyDescriptorPool, dpool),
                (vk.vkDestroyPipeline, pipe_w),
                (vk.vkDestroyPipeline, pipe_r),
                (vk.vkDestroyPipelineLayout, pl_w),
                (vk.vkDestroyPipelineLayout, pl_r),
                (vk.vkDestroyDescriptorSetLayout, dsl_w),
                (vk.vkDestroyDescriptorSetLayout, dsl_r),
                (vk.vkDestroyShaderModule, mod_w),
                (vk.vkDestroyShaderModule, mod_r),
                (vk.vkDestroyBuffer, buf_verify),
                (vk.vkDestroyBuffer, buf_out),
                (vk.vkDestroyBuffer, buf_in),
                (vk.vkFreeMemory, verify_mem),
                (vk.vkFreeMemory, imported_mem),
            ):
                if handle.value:
                    fn(device, handle, None)
            vk.vkDestroyDevice(device, None)
        if instance.value:
            vk.vkDestroyInstance(instance, None)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser(
        "vr-probe", help="inspect Steam Frame Vulkan/OpenXR layers and compositor render-target config"
    )
    zc = sub.add_parser(
        "zerocopy",
        help="run live Adreno 750 Turnip Vulkan <-> Hexagon v75 CDSP zero-copy dma-buf round-trip",
    )
    zc.add_argument("--run-on-device", action="store_true", required=True)
    zc.add_argument("--repeats", type=int, default=25)
    args = parser.parse_args(argv)

    if args.command == "vr-probe":
        status = cdsp.probe(require_qcom=False, require_hmx_mem=False)
        if status:
            return status
        print(json.dumps(inspect_vr_pipeline(), indent=2))
        return 0

    status = cdsp.probe(require_qcom=True, require_hmx_mem=True)
    if status:
        return status
    try:
        report = run_zerocopy_bridge(repeats=args.repeats)
        print(json.dumps(report, indent=2))
        return 0
    except Exception as error:
        print(f"FAIL Vulkan<->CDSP zero-copy bridge: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
