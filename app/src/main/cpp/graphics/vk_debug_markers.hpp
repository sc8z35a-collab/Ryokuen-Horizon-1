#pragma once

#ifdef __ANDROID__
#include <vulkan/vulkan.h>
#endif

namespace ryokuen::graphics {

// Debug/Profile-only VK_EXT_debug_utils scoped pass labels for Android Performance Analyzer (APA) (Q61:A).
// Compiles to zero instructions in Release builds (when neither NDEBUG-off nor APA/validation macros are defined).
#if defined(__ANDROID__) && (!defined(NDEBUG) || defined(RYOKUEN_ENABLE_VK_VALIDATION) || defined(RYOKUEN_ENABLE_APA_MARKERS))

struct DebugMarkerFunctions {
    PFN_vkCmdBeginDebugUtilsLabelEXT cmdBeginLabel{nullptr};
    PFN_vkCmdEndDebugUtilsLabelEXT cmdEndLabel{nullptr};

    void load(VkInstance instance) noexcept {
        if (instance == VK_NULL_HANDLE) {
            cmdBeginLabel = nullptr;
            cmdEndLabel = nullptr;
            return;
        }
        cmdBeginLabel = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
            vkGetInstanceProcAddr(instance, "vkCmdBeginDebugUtilsLabelEXT"));
        cmdEndLabel = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
            vkGetInstanceProcAddr(instance, "vkCmdEndDebugUtilsLabelEXT"));
    }

    [[nodiscard]] bool available() const noexcept {
        return cmdBeginLabel != nullptr && cmdEndLabel != nullptr;
    }
};

class ScopedDebugPassLabel {
public:
    ScopedDebugPassLabel(VkCommandBuffer cmd,
                         const DebugMarkerFunctions& fns,
                         const char* passName,
                         float r, float g, float b) noexcept
        : cmd_(cmd), endFn_(fns.cmdEndLabel) {
        if (fns.available() && cmd_ != VK_NULL_HANDLE && passName != nullptr) {
            VkDebugUtilsLabelEXT label{};
            label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
            label.pLabelName = passName;
            label.color[0] = r;
            label.color[1] = g;
            label.color[2] = b;
            label.color[3] = 1.0f;
            fns.cmdBeginLabel(cmd_, &label);
            active_ = true;
        }
    }

    ~ScopedDebugPassLabel() {
        if (active_ && endFn_ != nullptr && cmd_ != VK_NULL_HANDLE) {
            endFn_(cmd_);
        }
    }

    ScopedDebugPassLabel(const ScopedDebugPassLabel&) = delete;
    ScopedDebugPassLabel& operator=(const ScopedDebugPassLabel&) = delete;

private:
    VkCommandBuffer cmd_{VK_NULL_HANDLE};
    PFN_vkCmdEndDebugUtilsLabelEXT endFn_{nullptr};
    bool active_{false};
};

#else

struct DebugMarkerFunctions {
    template <typename T>
    void load(T) noexcept {}
    [[nodiscard]] constexpr bool available() const noexcept { return false; }
};

class ScopedDebugPassLabel {
public:
    template <typename CmdT>
    ScopedDebugPassLabel(CmdT, const DebugMarkerFunctions&, const char*, float, float, float) noexcept {}
};

#endif

} // namespace ryokuen::graphics
