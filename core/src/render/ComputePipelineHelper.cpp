#include "cfr/render/ComputePipelineHelper.h"
#include "FsrShaders.inc"
#include <iterator>
#include "cfr/common/Logger.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace cfr {

namespace {

// Minimal, 100% spec-compliant SPIR-V 1.0 binary assembler (compatible with Vulkan 1.0/1.1/1.2 & GCN 1.0).
// Uses BufferBlock + Uniform storage class (core Vulkan 1.0) and Function-scope variables (no SSA Phi bugs).
class Spirv10Builder {
public:
    uint32_t nextId() { return bound_++; }

    void op(uint16_t opcode, std::initializer_list<uint32_t> operands) {
        uint32_t wordCount = static_cast<uint32_t>(operands.size() + 1);
        body_.push_back((wordCount << 16) | opcode);
        for (uint32_t w : operands) body_.push_back(w);
    }

    void opStr(uint16_t opcode, std::initializer_list<uint32_t> prefix, const char* str, std::initializer_list<uint32_t> suffix = {}) {
        size_t len = std::strlen(str) + 1;
        size_t strWords = (len + 3) / 4;
        uint32_t wordCount = static_cast<uint32_t>(1 + prefix.size() + strWords + suffix.size());
        body_.push_back((wordCount << 16) | opcode);
        for (uint32_t w : prefix) body_.push_back(w);
        for (size_t i = 0; i < strWords; ++i) {
            uint32_t w = 0;
            for (size_t b = 0; b < 4; ++b) {
                size_t idx = i * 4 + b;
                if (idx < len) w |= static_cast<uint32_t>(static_cast<uint8_t>(str[idx])) << (b * 8);
            }
            body_.push_back(w);
        }
        for (uint32_t w : suffix) body_.push_back(w);
    }

    std::vector<uint32_t> finish() const {
        std::vector<uint32_t> out;
        out.reserve(5 + body_.size());
        out.push_back(0x07230203u); // SPIR-V Magic
        out.push_back(0x00010000u); // Version 1.0
        out.push_back(0u);          // Generator
        out.push_back(bound_);      // Bound
        out.push_back(0u);          // Schema
        out.insert(out.end(), body_.begin(), body_.end());
        return out;
    }

    // Standard SPIR-V 1.0 Opcodes
    static constexpr uint16_t OpCapability = 17;
    static constexpr uint16_t OpMemoryModel = 14;
    static constexpr uint16_t OpEntryPoint = 15;
    static constexpr uint16_t OpExecutionMode = 16;
    static constexpr uint16_t OpDecorate = 71;
    static constexpr uint16_t OpMemberDecorate = 72;
    static constexpr uint16_t OpTypeVoid = 19;
    static constexpr uint16_t OpTypeBool = 20;
    static constexpr uint16_t OpTypeInt = 21;
    static constexpr uint16_t OpTypeFloat = 22;
    static constexpr uint16_t OpTypeVector = 23;
    static constexpr uint16_t OpTypeRuntimeArray = 29;
    static constexpr uint16_t OpTypeStruct = 30;
    static constexpr uint16_t OpTypePointer = 32;
    static constexpr uint16_t OpTypeFunction = 33;
    static constexpr uint16_t OpConstant = 43;
    static constexpr uint16_t OpVariable = 59;
    static constexpr uint16_t OpFunction = 54;
    static constexpr uint16_t OpFunctionEnd = 56;
    static constexpr uint16_t OpLabel = 248;
    static constexpr uint16_t OpReturn = 253;
    static constexpr uint16_t OpLoad = 61;
    static constexpr uint16_t OpStore = 62;
    static constexpr uint16_t OpAccessChain = 65;
    static constexpr uint16_t OpCompositeExtract = 81;
    static constexpr uint16_t OpIAdd = 128;
    static constexpr uint16_t OpISub = 130;
    static constexpr uint16_t OpIMul = 132;
    static constexpr uint16_t OpUDiv = 134;
    static constexpr uint16_t OpBitwiseOr = 197;
    static constexpr uint16_t OpBitwiseXor = 198;
    static constexpr uint16_t OpBitwiseAnd = 199;
    static constexpr uint16_t OpShiftRightLogical = 194;
    static constexpr uint16_t OpShiftLeftLogical = 196;
    static constexpr uint16_t OpULessThan = 176;
    static constexpr uint16_t OpUGreaterThanEqual = 174;
    static constexpr uint16_t OpLogicalOr = 166;
    static constexpr uint16_t OpSelectionMerge = 247;
    static constexpr uint16_t OpLoopMerge = 246;
    static constexpr uint16_t OpBranch = 249;
    static constexpr uint16_t OpBranchConditional = 250;
    static constexpr uint16_t OpSelect = 169;

    // Storage classes & Decorations
    static constexpr uint32_t SC_Input = 1;
    static constexpr uint32_t SC_Uniform = 2;
    static constexpr uint32_t SC_Function = 7;
    static constexpr uint32_t SC_PushConstant = 9;

    static constexpr uint32_t Dec_Block = 2;
    static constexpr uint32_t Dec_BufferBlock = 3;
    static constexpr uint32_t Dec_ArrayStride = 6;
    static constexpr uint32_t Dec_BuiltIn = 11;
    static constexpr uint32_t Dec_Binding = 33;
    static constexpr uint32_t Dec_DescriptorSet = 34;
    static constexpr uint32_t Dec_Offset = 35;

    static constexpr uint32_t BuiltIn_GlobalInvocationId = 28;

private:
    uint32_t bound_ = 1;
    std::vector<uint32_t> body_;
};

// Shared SPIR-V 1.0 preamble: SrcBuf (set 0, binding 0), DstBuf (set 0, binding 1),
// PushConstant block (8 x uint32), gl_GlobalInvocationID, LocalSize(16, 16, 1).
struct CommonSpirvIds {
    uint32_t tVoid, tBool, tU32, tVec3U32, tRuntimeArrU32, tBufStruct;
    uint32_t tPtrUniformBuf, tPtrUniformU32, tPtrInputVec3, tPtrFuncU32;
    uint32_t tPcStruct, tPtrPcStruct, tPtrPcU32, tFnVoid;
    uint32_t vGlId, vSrcBuf, vDstBuf, vPc, fnMain;
    uint32_t c0, c1, c2, c3, c4, c5, c6, c7, c8, c16, c255, cAlphaMask;
};

CommonSpirvIds emitCommonComputeHeader(Spirv10Builder& b) {
    CommonSpirvIds id{};
    id.tVoid = b.nextId();
    id.tBool = b.nextId();
    id.tU32 = b.nextId();
    id.tVec3U32 = b.nextId();
    id.tRuntimeArrU32 = b.nextId();
    id.tBufStruct = b.nextId();
    id.tPtrUniformBuf = b.nextId();
    id.tPtrUniformU32 = b.nextId();
    id.tPtrInputVec3 = b.nextId();
    id.tPtrFuncU32 = b.nextId();
    id.tPcStruct = b.nextId();
    id.tPtrPcStruct = b.nextId();
    id.tPtrPcU32 = b.nextId();
    id.tFnVoid = b.nextId();
    id.vGlId = b.nextId();
    id.vSrcBuf = b.nextId();
    id.vDstBuf = b.nextId();
    id.vPc = b.nextId();
    id.fnMain = b.nextId();

    id.c0 = b.nextId();
    id.c1 = b.nextId();
    id.c2 = b.nextId();
    id.c3 = b.nextId();
    id.c4 = b.nextId();
    id.c5 = b.nextId();
    id.c6 = b.nextId();
    id.c7 = b.nextId();
    id.c8 = b.nextId();
    id.c16 = b.nextId();
    id.c255 = b.nextId();
    id.cAlphaMask = b.nextId();

    // Header capabilities & entry point
    b.op(Spirv10Builder::OpCapability, {1}); // Shader
    b.op(Spirv10Builder::OpMemoryModel, {0, 1}); // Logical, GLSL450
    b.opStr(Spirv10Builder::OpEntryPoint, {5, id.fnMain}, "main", {id.vGlId}); // 5 = GLCompute
    b.op(Spirv10Builder::OpExecutionMode, {id.fnMain, 17, 16, 16, 1}); // LocalSize 16x16x1

    // Decorations
    b.op(Spirv10Builder::OpDecorate, {id.vGlId, Spirv10Builder::Dec_BuiltIn, Spirv10Builder::BuiltIn_GlobalInvocationId});
    b.op(Spirv10Builder::OpDecorate, {id.tRuntimeArrU32, Spirv10Builder::Dec_ArrayStride, 4});
    b.op(Spirv10Builder::OpDecorate, {id.tBufStruct, Spirv10Builder::Dec_BufferBlock});
    b.op(Spirv10Builder::OpMemberDecorate, {id.tBufStruct, 0, Spirv10Builder::Dec_Offset, 0});
    b.op(Spirv10Builder::OpDecorate, {id.vSrcBuf, Spirv10Builder::Dec_DescriptorSet, 0});
    b.op(Spirv10Builder::OpDecorate, {id.vSrcBuf, Spirv10Builder::Dec_Binding, 0});
    b.op(Spirv10Builder::OpDecorate, {id.vDstBuf, Spirv10Builder::Dec_DescriptorSet, 0});
    b.op(Spirv10Builder::OpDecorate, {id.vDstBuf, Spirv10Builder::Dec_Binding, 1});

    b.op(Spirv10Builder::OpDecorate, {id.tPcStruct, Spirv10Builder::Dec_Block});
    for (uint32_t m = 0; m < 8; ++m) {
        b.op(Spirv10Builder::OpMemberDecorate, {id.tPcStruct, m, Spirv10Builder::Dec_Offset, m * 4});
    }

    // Types
    b.op(Spirv10Builder::OpTypeVoid, {id.tVoid});
    b.op(Spirv10Builder::OpTypeBool, {id.tBool});
    b.op(Spirv10Builder::OpTypeInt, {id.tU32, 32, 0}); // uint32
    b.op(Spirv10Builder::OpTypeVector, {id.tVec3U32, id.tU32, 3});
    b.op(Spirv10Builder::OpTypeRuntimeArray, {id.tRuntimeArrU32, id.tU32});
    b.op(Spirv10Builder::OpTypeStruct, {id.tBufStruct, id.tRuntimeArrU32});
    b.op(Spirv10Builder::OpTypePointer, {id.tPtrUniformBuf, Spirv10Builder::SC_Uniform, id.tBufStruct});
    b.op(Spirv10Builder::OpTypePointer, {id.tPtrUniformU32, Spirv10Builder::SC_Uniform, id.tU32});
    b.op(Spirv10Builder::OpTypePointer, {id.tPtrInputVec3, Spirv10Builder::SC_Input, id.tVec3U32});
    b.op(Spirv10Builder::OpTypePointer, {id.tPtrFuncU32, Spirv10Builder::SC_Function, id.tU32});
    b.op(Spirv10Builder::OpTypeStruct, {id.tPcStruct, id.tU32, id.tU32, id.tU32, id.tU32, id.tU32, id.tU32, id.tU32, id.tU32});
    b.op(Spirv10Builder::OpTypePointer, {id.tPtrPcStruct, Spirv10Builder::SC_PushConstant, id.tPcStruct});
    b.op(Spirv10Builder::OpTypePointer, {id.tPtrPcU32, Spirv10Builder::SC_PushConstant, id.tU32});
    b.op(Spirv10Builder::OpTypeFunction, {id.tFnVoid, id.tVoid});

    // Constants
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c0, 0});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c1, 1});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c2, 2});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c3, 3});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c4, 4});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c5, 5});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c6, 6});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c7, 7});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c8, 8});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c16, 16});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.c255, 255});
    b.op(Spirv10Builder::OpConstant, {id.tU32, id.cAlphaMask, 0xFF000000u});

    // Global variables
    b.op(Spirv10Builder::OpVariable, {id.tPtrInputVec3, id.vGlId, Spirv10Builder::SC_Input});
    b.op(Spirv10Builder::OpVariable, {id.tPtrUniformBuf, id.vSrcBuf, Spirv10Builder::SC_Uniform});
    b.op(Spirv10Builder::OpVariable, {id.tPtrUniformBuf, id.vDstBuf, Spirv10Builder::SC_Uniform});
    b.op(Spirv10Builder::OpVariable, {id.tPtrPcStruct, id.vPc, Spirv10Builder::SC_PushConstant});

    return id;
}

uint32_t loadPcField(Spirv10Builder& b, const CommonSpirvIds& id, uint32_t memberConstId) {
    uint32_t ptr = b.nextId();
    uint32_t val = b.nextId();
    b.op(Spirv10Builder::OpAccessChain, {id.tPtrPcU32, ptr, id.vPc, memberConstId});
    b.op(Spirv10Builder::OpLoad, {id.tU32, val, ptr});
    return val;
}

uint32_t loadBufU32(Spirv10Builder& b, const CommonSpirvIds& id, uint32_t bufVar, uint32_t idxId) {
    uint32_t ptr = b.nextId();
    uint32_t val = b.nextId();
    b.op(Spirv10Builder::OpAccessChain, {id.tPtrUniformU32, ptr, bufVar, id.c0, idxId});
    b.op(Spirv10Builder::OpLoad, {id.tU32, val, ptr});
    return val;
}

void storeBufU32(Spirv10Builder& b, const CommonSpirvIds& id, uint32_t bufVar, uint32_t idxId, uint32_t valId) {
    uint32_t ptr = b.nextId();
    b.op(Spirv10Builder::OpAccessChain, {id.tPtrUniformU32, ptr, bufVar, id.c0, idxId});
    b.op(Spirv10Builder::OpStore, {ptr, valId});
}

} // namespace

// Procedural GPU Compute Scene Shader (SPIR-V 1.0):
// Renders a multi-iteration shading loop per pixel (configurable ALU load) into RGBA8 DstBuf.
std::vector<uint32_t> VulkanComputeRunner::buildSceneSpirv() {
    Spirv10Builder b;
    auto id = emitCommonComputeHeader(b);

    uint32_t cPrime = b.nextId();
    b.op(Spirv10Builder::OpConstant, {id.tU32, cPrime, 2654435761u});

    b.op(Spirv10Builder::OpFunction, {id.tVoid, id.fnMain, 0, id.tFnVoid});
    uint32_t lblEntry = b.nextId();
    b.op(Spirv10Builder::OpLabel, {lblEntry});

    uint32_t varI = b.nextId();
    uint32_t varAcc = b.nextId();
    b.op(Spirv10Builder::OpVariable, {id.tPtrFuncU32, varI, Spirv10Builder::SC_Function});
    b.op(Spirv10Builder::OpVariable, {id.tPtrFuncU32, varAcc, Spirv10Builder::SC_Function});

    uint32_t gid = b.nextId();
    uint32_t gx = b.nextId();
    uint32_t gy = b.nextId();
    b.op(Spirv10Builder::OpLoad, {id.tVec3U32, gid, id.vGlId});
    b.op(Spirv10Builder::OpCompositeExtract, {id.tU32, gx, gid, 0});
    b.op(Spirv10Builder::OpCompositeExtract, {id.tU32, gy, gid, 1});

    uint32_t dstW = loadPcField(b, id, id.c0);
    uint32_t dstH = loadPcField(b, id, id.c1);
    uint32_t yOff = loadPcField(b, id, id.c4);
    uint32_t frameIdx = loadPcField(b, id, id.c5);
    uint32_t iters = loadPcField(b, id, id.c6);

    uint32_t outX = b.nextId();
    uint32_t outY = b.nextId();
    uint32_t oob = b.nextId();
    b.op(Spirv10Builder::OpUGreaterThanEqual, {id.tBool, outX, gx, dstW});
    b.op(Spirv10Builder::OpUGreaterThanEqual, {id.tBool, outY, gy, dstH});
    b.op(Spirv10Builder::OpLogicalOr, {id.tBool, oob, outX, outY});

    uint32_t lblRet = b.nextId();
    uint32_t lblBody = b.nextId();
    b.op(Spirv10Builder::OpSelectionMerge, {lblBody, 0});
    b.op(Spirv10Builder::OpBranchConditional, {oob, lblRet, lblBody});

    b.op(Spirv10Builder::OpLabel, {lblRet});
    b.op(Spirv10Builder::OpReturn, {});

    b.op(Spirv10Builder::OpLabel, {lblBody});
    // Initial seed from (gx, gy + yOff, frameIdx)
    uint32_t absY = b.nextId();
    uint32_t s1 = b.nextId();
    uint32_t s2 = b.nextId();
    uint32_t s3 = b.nextId();
    b.op(Spirv10Builder::OpIAdd, {id.tU32, absY, gy, yOff});
    b.op(Spirv10Builder::OpIMul, {id.tU32, s1, absY, dstW});
    b.op(Spirv10Builder::OpIAdd, {id.tU32, s2, s1, gx});
    b.op(Spirv10Builder::OpIAdd, {id.tU32, s3, s2, frameIdx});
    b.op(Spirv10Builder::OpStore, {varAcc, s3});
    b.op(Spirv10Builder::OpStore, {varI, id.c0});

    uint32_t lblLoopHdr = b.nextId();
    uint32_t lblLoopBody = b.nextId();
    uint32_t lblLoopCont = b.nextId();
    uint32_t lblAfterLoop = b.nextId();
    b.op(Spirv10Builder::OpBranch, {lblLoopHdr});

    b.op(Spirv10Builder::OpLabel, {lblLoopHdr});
    uint32_t curI = b.nextId();
    uint32_t cond = b.nextId();
    b.op(Spirv10Builder::OpLoad, {id.tU32, curI, varI});
    b.op(Spirv10Builder::OpULessThan, {id.tBool, cond, curI, iters});
    b.op(Spirv10Builder::OpLoopMerge, {lblAfterLoop, lblLoopCont, 0});
    b.op(Spirv10Builder::OpBranchConditional, {cond, lblLoopBody, lblAfterLoop});

    b.op(Spirv10Builder::OpLabel, {lblLoopBody});
    uint32_t curAcc = b.nextId();
    uint32_t mulA = b.nextId();
    uint32_t shrA = b.nextId();
    uint32_t xorA = b.nextId();
    uint32_t addA = b.nextId();
    b.op(Spirv10Builder::OpLoad, {id.tU32, curAcc, varAcc});
    b.op(Spirv10Builder::OpIMul, {id.tU32, mulA, curAcc, cPrime});
    b.op(Spirv10Builder::OpShiftRightLogical, {id.tU32, shrA, mulA, id.c7});
    b.op(Spirv10Builder::OpBitwiseXor, {id.tU32, xorA, mulA, shrA});
    b.op(Spirv10Builder::OpIAdd, {id.tU32, addA, xorA, curI});
    b.op(Spirv10Builder::OpStore, {varAcc, addA});
    b.op(Spirv10Builder::OpBranch, {lblLoopCont});

    b.op(Spirv10Builder::OpLabel, {lblLoopCont});
    uint32_t nextI = b.nextId();
    b.op(Spirv10Builder::OpIAdd, {id.tU32, nextI, curI, id.c1});
    b.op(Spirv10Builder::OpStore, {varI, nextI});
    b.op(Spirv10Builder::OpBranch, {lblLoopHdr});

    b.op(Spirv10Builder::OpLabel, {lblAfterLoop});
    uint32_t finalAcc = b.nextId();
    uint32_t pixel = b.nextId();
    uint32_t rowOff = b.nextId();
    uint32_t outIdx = b.nextId();
    b.op(Spirv10Builder::OpLoad, {id.tU32, finalAcc, varAcc});
    b.op(Spirv10Builder::OpBitwiseOr, {id.tU32, pixel, finalAcc, id.cAlphaMask});
    b.op(Spirv10Builder::OpIMul, {id.tU32, rowOff, gy, dstW});
    b.op(Spirv10Builder::OpIAdd, {id.tU32, outIdx, rowOff, gx});
    storeBufU32(b, id, id.vDstBuf, outIdx, pixel);

    b.op(Spirv10Builder::OpReturn, {});
    b.op(Spirv10Builder::OpFunctionEnd, {});
    return b.finish();
}

// FSR 1.0 Pass 1 (EASU) and Pass 2 (RCAS): real AMD FidelityFX algorithms (12-tap edge-adaptive Lanczos-like
// kernel + contrast-adaptive sharpening), written in GLSL (core/shaders/*.comp) and precompiled to SPIR-V 1.0.
std::vector<uint32_t> VulkanComputeRunner::buildEasuSpirv() {
    return std::vector<uint32_t>(std::begin(shaders::kFsr1EasuSpv), std::end(shaders::kFsr1EasuSpv));
}

std::vector<uint32_t> VulkanComputeRunner::buildRcasSpirv() {
    return std::vector<uint32_t>(std::begin(shaders::kFsr1RcasSpv), std::end(shaders::kFsr1RcasSpv));
}

VulkanComputeRunner::~VulkanComputeRunner() {
    shutdown();
}

bool VulkanComputeRunner::initialize(const VulkanContext& vkCtx, int gpuSlot) {
    shutdown();
    if (!vkCtx.isInitialized() || vkCtx.instance() == VK_NULL_HANDLE) {
        lastError_ = "VulkanContext не инициализирован";
        return false;
    }

    const VulkanGpuDevice* refGpu = (gpuSlot == 0) ? vkCtx.primaryDevice() : vkCtx.secondaryDevice();
    if (!refGpu || !refGpu->valid) {
        lastError_ = "GPU slot " + std::to_string(gpuSlot) + " недоступен в Vulkan";
        return false;
    }

    physDev_ = refGpu->physicalDevice;
    deviceName_ = refGpu->deviceName;
    memProps_ = refGpu->memProps;

    auto pfnGetInst = vkCtx.getInstanceProcAddr();
    auto pfnGetDev = vkCtx.getDeviceProcAddr();
    if (auto pfnProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(pfnGetInst(vkCtx.instance(), "vkGetPhysicalDeviceProperties"))) {
        VkPhysicalDeviceProperties pp{};
        pfnProps(physDev_, &pp);
        maxStorageRange_ = pp.limits.maxStorageBufferRange;
    }
    auto pfnGetQProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        pfnGetInst(vkCtx.instance(), "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto pfnCreateDev = reinterpret_cast<PFN_vkCreateDevice>(
        pfnGetInst(vkCtx.instance(), "vkCreateDevice"));

    if (!pfnGetQProps || !pfnCreateDev || !pfnGetDev) {
        lastError_ = "Обязательные функции Vulkan Compute недоступны";
        return false;
    }

    uint32_t qCount = 0;
    pfnGetQProps(physDev_, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    pfnGetQProps(physDev_, &qCount, qProps.data());

    // Prefer dedicated Async Compute queue, fallback to Graphics+Compute queue
    uint32_t asyncCompIdx = UINT32_MAX;
    uint32_t anyCompIdx = UINT32_MAX;
    for (uint32_t i = 0; i < qCount; ++i) {
        if (qProps[i].queueCount == 0) continue;
        if (qProps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            if (!(qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && asyncCompIdx == UINT32_MAX) {
                asyncCompIdx = i;
            }
            if (anyCompIdx == UINT32_MAX) anyCompIdx = i;
        }
    }

    computeQueueFamily_ = (asyncCompIdx != UINT32_MAX) ? asyncCompIdx : anyCompIdx;
    if (computeQueueFamily_ == UINT32_MAX) {
        lastError_ = "Не найдена очередь VK_QUEUE_COMPUTE_BIT на " + deviceName_;
        return false;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = computeQueueFamily_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkResult r = pfnCreateDev(physDev_, &dci, nullptr, &device_);
    if (r != VK_SUCCESS || device_ == VK_NULL_HANDLE) {
        lastError_ = "vkCreateDevice для ComputeRunner завершился с ошибкой " + std::to_string(static_cast<int>(r));
        return false;
    }

    auto loadFn = [&](const char* name) { return pfnGetDev(device_, name); };
    pfnDestroyDevice_ = reinterpret_cast<PFN_vkDestroyDevice>(loadFn("vkDestroyDevice"));
    pfnGetDeviceQueue_ = reinterpret_cast<PFN_vkGetDeviceQueue>(loadFn("vkGetDeviceQueue"));
    pfnDeviceWaitIdle_ = reinterpret_cast<PFN_vkDeviceWaitIdle>(loadFn("vkDeviceWaitIdle"));
    pfnCreateCommandPool_ = reinterpret_cast<PFN_vkCreateCommandPool>(loadFn("vkCreateCommandPool"));
    pfnDestroyCommandPool_ = reinterpret_cast<PFN_vkDestroyCommandPool>(loadFn("vkDestroyCommandPool"));
    pfnAllocateCommandBuffers_ = reinterpret_cast<PFN_vkAllocateCommandBuffers>(loadFn("vkAllocateCommandBuffers"));
    pfnFreeCommandBuffers_ = reinterpret_cast<PFN_vkFreeCommandBuffers>(loadFn("vkFreeCommandBuffers"));
    pfnBeginCommandBuffer_ = reinterpret_cast<PFN_vkBeginCommandBuffer>(loadFn("vkBeginCommandBuffer"));
    pfnEndCommandBuffer_ = reinterpret_cast<PFN_vkEndCommandBuffer>(loadFn("vkEndCommandBuffer"));
    pfnCmdBindPipeline_ = reinterpret_cast<PFN_vkCmdBindPipeline>(loadFn("vkCmdBindPipeline"));
    pfnCmdBindDescriptorSets_ = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(loadFn("vkCmdBindDescriptorSets"));
    pfnCmdPushConstants_ = reinterpret_cast<PFN_vkCmdPushConstants>(loadFn("vkCmdPushConstants"));
    pfnCmdDispatch_ = reinterpret_cast<PFN_vkCmdDispatch>(loadFn("vkCmdDispatch"));
    pfnCmdCopyBuffer_ = reinterpret_cast<PFN_vkCmdCopyBuffer>(loadFn("vkCmdCopyBuffer"));
    pfnQueueSubmit_ = reinterpret_cast<PFN_vkQueueSubmit>(loadFn("vkQueueSubmit"));
    pfnCreateFence_ = reinterpret_cast<PFN_vkCreateFence>(loadFn("vkCreateFence"));
    pfnDestroyFence_ = reinterpret_cast<PFN_vkDestroyFence>(loadFn("vkDestroyFence"));
    pfnWaitForFences_ = reinterpret_cast<PFN_vkWaitForFences>(loadFn("vkWaitForFences"));
    pfnCreateBuffer_ = reinterpret_cast<PFN_vkCreateBuffer>(loadFn("vkCreateBuffer"));
    pfnDestroyBuffer_ = reinterpret_cast<PFN_vkDestroyBuffer>(loadFn("vkDestroyBuffer"));
    pfnGetBufferMemoryRequirements_ = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(loadFn("vkGetBufferMemoryRequirements"));
    pfnAllocateMemory_ = reinterpret_cast<PFN_vkAllocateMemory>(loadFn("vkAllocateMemory"));
    pfnFreeMemory_ = reinterpret_cast<PFN_vkFreeMemory>(loadFn("vkFreeMemory"));
    pfnBindBufferMemory_ = reinterpret_cast<PFN_vkBindBufferMemory>(loadFn("vkBindBufferMemory"));
    pfnMapMemory_ = reinterpret_cast<PFN_vkMapMemory>(loadFn("vkMapMemory"));
    pfnUnmapMemory_ = reinterpret_cast<PFN_vkUnmapMemory>(loadFn("vkUnmapMemory"));
    pfnCreateShaderModule_ = reinterpret_cast<PFN_vkCreateShaderModule>(loadFn("vkCreateShaderModule"));
    pfnDestroyShaderModule_ = reinterpret_cast<PFN_vkDestroyShaderModule>(loadFn("vkDestroyShaderModule"));
    pfnCreateDescriptorSetLayout_ = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(loadFn("vkCreateDescriptorSetLayout"));
    pfnDestroyDescriptorSetLayout_ = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(loadFn("vkDestroyDescriptorSetLayout"));
    pfnCreatePipelineLayout_ = reinterpret_cast<PFN_vkCreatePipelineLayout>(loadFn("vkCreatePipelineLayout"));
    pfnDestroyPipelineLayout_ = reinterpret_cast<PFN_vkDestroyPipelineLayout>(loadFn("vkDestroyPipelineLayout"));
    pfnCreateComputePipelines_ = reinterpret_cast<PFN_vkCreateComputePipelines>(loadFn("vkCreateComputePipelines"));
    pfnDestroyPipeline_ = reinterpret_cast<PFN_vkDestroyPipeline>(loadFn("vkDestroyPipeline"));
    pfnCreateDescriptorPool_ = reinterpret_cast<PFN_vkCreateDescriptorPool>(loadFn("vkCreateDescriptorPool"));
    pfnDestroyDescriptorPool_ = reinterpret_cast<PFN_vkDestroyDescriptorPool>(loadFn("vkDestroyDescriptorPool"));
    pfnAllocateDescriptorSets_ = reinterpret_cast<PFN_vkAllocateDescriptorSets>(loadFn("vkAllocateDescriptorSets"));
    pfnUpdateDescriptorSets_ = reinterpret_cast<PFN_vkUpdateDescriptorSets>(loadFn("vkUpdateDescriptorSets"));

    pfnGetDeviceQueue_(device_, computeQueueFamily_, 0, &computeQueue_);

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = computeQueueFamily_;
    if (pfnCreateCommandPool_(device_, &cpci, nullptr, &cmdPool_) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    // Descriptor set layout: binding 0 (SrcBuf), binding 1 (DstBuf)
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dslCi{};
    dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslCi.bindingCount = 2;
    dslCi.pBindings = bindings;
    if (pfnCreateDescriptorSetLayout_(device_, &dslCi, nullptr, &descSetLayout_) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(ComputePushConstants);

    VkPipelineLayoutCreateInfo plCi{};
    plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &descSetLayout_;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcRange;
    if (pfnCreatePipelineLayout_(device_, &plCi, nullptr, &pipelineLayout_) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    poolSize.descriptorCount = 4;

    VkDescriptorPoolCreateInfo dpCi{};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 2;
    dpCi.poolSizeCount = 1;
    dpCi.pPoolSizes = &poolSize;
    if (pfnCreateDescriptorPool_(device_, &dpCi, nullptr, &descPool_) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    VkDescriptorSetAllocateInfo dsAi{};
    dsAi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAi.descriptorPool = descPool_;
    dsAi.descriptorSetCount = 1;
    dsAi.pSetLayouts = &descSetLayout_;
    if (pfnAllocateDescriptorSets_(device_, &dsAi, &descSet_) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    // Build all 3 SPIR-V 1.0 compute pipelines (Scene, FSR 1 EASU, FSR 1 RCAS)
    if (!createPipelineFromSpirv(buildSceneSpirv(), scenePipeline_) ||
        !createPipelineFromSpirv(buildEasuSpirv(), easuPipeline_) ||
        !createPipelineFromSpirv(buildRcasSpirv(), rcasPipeline_)) {
        Logger::warn("VulkanComputeRunner", "Failed to compile SPIR-V 1.0 compute pipelines on '{}': {}", deviceName_, lastError_);
        shutdown();
        return false;
    }

    valid_ = true;
    Logger::info("VulkanComputeRunner", "Initialized Vulkan 1.1 Compute + FSR 1 (EASU/RCAS) pipelines on '{}'", deviceName_);
    return true;
}

bool VulkanComputeRunner::createPipelineFromSpirv(const std::vector<uint32_t>& spirv, VkPipeline& outPipeline) {
    VkShaderModuleCreateInfo smCi{};
    smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smCi.codeSize = spirv.size() * sizeof(uint32_t);
    smCi.pCode = spirv.data();

    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = pfnCreateShaderModule_(device_, &smCi, nullptr, &mod);
    if (r != VK_SUCCESS) {
        lastError_ = "vkCreateShaderModule failed (" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }

    VkComputePipelineCreateInfo cpCi{};
    cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpCi.stage.module = mod;
    cpCi.stage.pName = "main";
    cpCi.layout = pipelineLayout_;

    r = pfnCreateComputePipelines_(device_, VK_NULL_HANDLE, 1, &cpCi, nullptr, &outPipeline);
    pfnDestroyShaderModule_(device_, mod, nullptr);
    if (r != VK_SUCCESS) {
        lastError_ = "vkCreateComputePipelines failed (" + std::to_string(static_cast<int>(r)) + ")";
        return false;
    }
    return true;
}

void VulkanComputeRunner::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        if (pfnDeviceWaitIdle_) pfnDeviceWaitIdle_(device_);
        if (scenePipeline_ && pfnDestroyPipeline_) pfnDestroyPipeline_(device_, scenePipeline_, nullptr);
        if (easuPipeline_ && pfnDestroyPipeline_) pfnDestroyPipeline_(device_, easuPipeline_, nullptr);
        if (rcasPipeline_ && pfnDestroyPipeline_) pfnDestroyPipeline_(device_, rcasPipeline_, nullptr);
        for (VkPipeline p : customPipelines_) if (p && pfnDestroyPipeline_) pfnDestroyPipeline_(device_, p, nullptr);
        if (descPool_ && pfnDestroyDescriptorPool_) pfnDestroyDescriptorPool_(device_, descPool_, nullptr);
        if (pipelineLayout_ && pfnDestroyPipelineLayout_) pfnDestroyPipelineLayout_(device_, pipelineLayout_, nullptr);
        if (descSetLayout_ && pfnDestroyDescriptorSetLayout_) pfnDestroyDescriptorSetLayout_(device_, descSetLayout_, nullptr);
        if (cmdPool_ && pfnDestroyCommandPool_) pfnDestroyCommandPool_(device_, cmdPool_, nullptr);
        if (pfnDestroyDevice_) pfnDestroyDevice_(device_, nullptr);
    }
    scenePipeline_ = VK_NULL_HANDLE;
    easuPipeline_ = VK_NULL_HANDLE;
    rcasPipeline_ = VK_NULL_HANDLE;
    customPipelines_.clear();
    descPool_ = VK_NULL_HANDLE;
    descSet_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descSetLayout_ = VK_NULL_HANDLE;
    cmdPool_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    valid_ = false;
}

bool VulkanComputeRunner::allocateDeviceBuffer(uint64_t sizeBytes, VulkanBufferAllocation& outAlloc) const {
    if (!valid_ || sizeBytes == 0) return false;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = sizeBytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (pfnCreateBuffer_(device_, &bci, nullptr, &outAlloc.buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    pfnGetBufferMemoryRequirements_(device_, outAlloc.buffer, &req);
    uint32_t idx = VulkanContext::findMemoryTypeIndex(memProps_, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (idx == UINT32_MAX) {
        pfnDestroyBuffer_(device_, outAlloc.buffer, nullptr);
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = idx;
    if (pfnAllocateMemory_(device_, &mai, nullptr, &outAlloc.memory) != VK_SUCCESS) {
        pfnDestroyBuffer_(device_, outAlloc.buffer, nullptr);
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }

    if (pfnBindBufferMemory_(device_, outAlloc.buffer, outAlloc.memory, 0) != VK_SUCCESS) {
        freeBuffer(outAlloc);
        return false;
    }
    outAlloc.sizeBytes = sizeBytes;
    outAlloc.memoryTypeIndex = idx;
    return true;
}

bool VulkanComputeRunner::allocateStagingBuffer(uint64_t sizeBytes, bool isReadback, VulkanBufferAllocation& outAlloc) const {
    if (!valid_ || sizeBytes == 0) return false;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = sizeBytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (pfnCreateBuffer_(device_, &bci, nullptr, &outAlloc.buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    pfnGetBufferMemoryRequirements_(device_, outAlloc.buffer, &req);
    VkMemoryPropertyFlags reqFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryPropertyFlags prefFlags = isReadback ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0;
    uint32_t idx = VulkanContext::findMemoryTypeIndex(memProps_, req.memoryTypeBits, reqFlags, prefFlags);
    if (idx == UINT32_MAX) {
        idx = VulkanContext::findMemoryTypeIndex(memProps_, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, prefFlags);
    }
    if (idx == UINT32_MAX) {
        pfnDestroyBuffer_(device_, outAlloc.buffer, nullptr);
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = idx;
    if (pfnAllocateMemory_(device_, &mai, nullptr, &outAlloc.memory) != VK_SUCCESS) {
        pfnDestroyBuffer_(device_, outAlloc.buffer, nullptr);
        outAlloc.buffer = VK_NULL_HANDLE;
        return false;
    }
    if (pfnBindBufferMemory_(device_, outAlloc.buffer, outAlloc.memory, 0) != VK_SUCCESS ||
        pfnMapMemory_(device_, outAlloc.memory, 0, sizeBytes, 0, &outAlloc.mappedPtr) != VK_SUCCESS) {
        freeBuffer(outAlloc);
        return false;
    }
    outAlloc.sizeBytes = sizeBytes;
    outAlloc.memoryTypeIndex = idx;
    return true;
}

void VulkanComputeRunner::freeBuffer(VulkanBufferAllocation& alloc) const {
    if (device_ == VK_NULL_HANDLE) return;
    if (alloc.mappedPtr && alloc.memory) {
        pfnUnmapMemory_(device_, alloc.memory);
        alloc.mappedPtr = nullptr;
    }
    if (alloc.buffer) {
        pfnDestroyBuffer_(device_, alloc.buffer, nullptr);
        alloc.buffer = VK_NULL_HANDLE;
    }
    if (alloc.memory) {
        pfnFreeMemory_(device_, alloc.memory, nullptr);
        alloc.memory = VK_NULL_HANDLE;
    }
    alloc.sizeBytes = 0;
}

bool VulkanComputeRunner::dispatchPipelineInternal(
    VkPipeline pipeline,
    VkBuffer srcBuffer,
    uint64_t srcBytes,
    VkBuffer dstBuffer,
    uint64_t dstBytes,
    const ComputePushConstants& pc,
    uint32_t groupCountX,
    uint32_t groupCountY,
    double& outDurationMs) {
    if (!valid_ || pipeline == VK_NULL_HANDLE) return false;

    std::lock_guard<std::mutex> lock(mutex_);

    VkDescriptorBufferInfo srcInfo{srcBuffer, 0, srcBytes};
    VkDescriptorBufferInfo dstInfo{dstBuffer, 0, dstBytes};
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = descSet_;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[0].pBufferInfo = &srcInfo;

    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = descSet_;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &dstInfo;
    pfnUpdateDescriptorSets_(device_, 2, writes, 0, nullptr);

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cmdPool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (pfnAllocateCommandBuffers_(device_, &cbai, &cmd) != VK_SUCCESS) return false;

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBeginCommandBuffer_(cmd, &bi);
    pfnCmdBindPipeline_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    pfnCmdBindDescriptorSets_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descSet_, 0, nullptr);
    pfnCmdPushConstants_(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ComputePushConstants), &pc);
    pfnCmdDispatch_(cmd, groupCountX, groupCountY, 1);
    pfnEndCommandBuffer_(cmd);

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    pfnCreateFence_(device_, &fci, nullptr, &fence);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;

    auto t0 = std::chrono::steady_clock::now();
    VkResult r = pfnQueueSubmit_(computeQueue_, 1, &si, fence);
    if (r == VK_SUCCESS) {
        r = pfnWaitForFences_(device_, 1, &fence, VK_TRUE, 10ULL * 1000ULL * 1000ULL * 1000ULL);
    }
    auto t1 = std::chrono::steady_clock::now();
    outDurationMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    pfnDestroyFence_(device_, fence, nullptr);
    pfnFreeCommandBuffers_(device_, cmdPool_, 1, &cmd);
    return (r == VK_SUCCESS);
}

int VulkanComputeRunner::addCustomPipeline(const uint32_t* spirv, size_t wordCount) {
    if (!valid_) return -1;
    std::vector<uint32_t> code(spirv, spirv + wordCount);
    VkPipeline p = VK_NULL_HANDLE;
    if (!createPipelineFromSpirv(code, p)) return -1;
    customPipelines_.push_back(p);
    return static_cast<int>(customPipelines_.size() - 1);
}

bool VulkanComputeRunner::dispatchCustom(
    int pipelineId, VkBuffer srcBuffer, uint64_t srcBytes, VkBuffer dstBuffer, uint64_t dstBytes,
    const ComputePushConstants& pc, uint32_t gx, uint32_t gy, double& outDurationMs) {
    if (pipelineId < 0 || static_cast<size_t>(pipelineId) >= customPipelines_.size()) return false;
    return dispatchPipelineInternal(customPipelines_[static_cast<size_t>(pipelineId)], srcBuffer, srcBytes, dstBuffer, dstBytes, pc, gx, gy, outDurationMs);
}

uint64_t VulkanComputeRunner::deviceLocalHeapBytes() const {
    uint64_t total = 0;
    for (uint32_t i = 0; i < memProps_.memoryHeapCount; ++i) {
        if (memProps_.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) total += memProps_.memoryHeaps[i].size;
    }
    return total;
}

bool VulkanComputeRunner::dispatchScene(
    VkBuffer dstBuffer,
    uint64_t dstBytes,
    const ComputePushConstants& pc,
    uint32_t rowsToRender,
    double& outDurationMs) {
    uint32_t gx = (pc.dstWidth + 15u) / 16u;
    uint32_t gy = (rowsToRender + 15u) / 16u;
    return dispatchPipelineInternal(scenePipeline_, dstBuffer, dstBytes, dstBuffer, dstBytes, pc, gx, gy, outDurationMs);
}

bool VulkanComputeRunner::dispatchFsr1Easu(
    VkBuffer srcBuffer,
    uint64_t srcBytes,
    VkBuffer dstBuffer,
    uint64_t dstBytes,
    const ComputePushConstants& pc,
    double& outDurationMs) {
    uint32_t gx = (pc.dstWidth + 15u) / 16u;
    uint32_t gy = (pc.dstHeight + 15u) / 16u;
    return dispatchPipelineInternal(easuPipeline_, srcBuffer, srcBytes, dstBuffer, dstBytes, pc, gx, gy, outDurationMs);
}

bool VulkanComputeRunner::dispatchFsr1Rcas(
    VkBuffer srcBuffer,
    uint64_t srcBytes,
    VkBuffer dstBuffer,
    uint64_t dstBytes,
    const ComputePushConstants& pc,
    double& outDurationMs) {
    uint32_t gx = (pc.dstWidth + 15u) / 16u;
    uint32_t gy = (pc.dstHeight + 15u) / 16u;
    return dispatchPipelineInternal(rcasPipeline_, srcBuffer, srcBytes, dstBuffer, dstBytes, pc, gx, gy, outDurationMs);
}

bool VulkanComputeRunner::copyBufferSync(
    VkBuffer srcBuffer,
    uint64_t srcOffset,
    VkBuffer dstBuffer,
    uint64_t dstOffset,
    uint64_t sizeBytes,
    double& outDurationMs) {
    if (!valid_ || sizeBytes == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);

    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cmdPool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (pfnAllocateCommandBuffers_(device_, &cbai, &cmd) != VK_SUCCESS) return false;

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pfnBeginCommandBuffer_(cmd, &bi);
    VkBufferCopy copy{srcOffset, dstOffset, sizeBytes};
    pfnCmdCopyBuffer_(cmd, srcBuffer, dstBuffer, 1, &copy);
    pfnEndCommandBuffer_(cmd);

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    pfnCreateFence_(device_, &fci, nullptr, &fence);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;

    auto t0 = std::chrono::steady_clock::now();
    VkResult r = pfnQueueSubmit_(computeQueue_, 1, &si, fence);
    if (r == VK_SUCCESS) {
        r = pfnWaitForFences_(device_, 1, &fence, VK_TRUE, 10ULL * 1000ULL * 1000ULL * 1000ULL);
    }
    auto t1 = std::chrono::steady_clock::now();
    outDurationMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    pfnDestroyFence_(device_, fence, nullptr);
    pfnFreeCommandBuffers_(device_, cmdPool_, 1, &cmd);
    return (r == VK_SUCCESS);
}

} // namespace cfr
