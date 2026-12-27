#pragma once
// DirectInput 8 硬件输入过滤纯逻辑：
// 用于拦截 IDirectInputDevice8A::GetDeviceState / GetDeviceData 漏给游戏的鼠标点击、滚轮与键盘事件，
// 不依赖任何游戏 DLL 符号，可独立进行离线单元测试。

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gdia::overlay::dinput {

// 与 Windows x64 <dinput.h> 的 DIDEVICEOBJECTDATA 完全一致（自 DirectX 8 起冻结为 24 字节）
struct ObjectData {
    uint32_t dwOfs;
    uint32_t dwData;
    uint32_t dwTimeStamp;
    uint32_t dwSequence;
    uintptr_t uAppData;
};
static_assert(sizeof(ObjectData) == 24, "x64 DIDEVICEOBJECTDATA 必须为 24 字节");

constexpr uint32_t kDimofsZ = 8;
constexpr uint32_t kDimofsButton0 = 12;
constexpr uint32_t kDimofsButton7 = 19;
constexpr uint32_t kDikEscape = 0x01;
constexpr uint32_t kDigddPeek = 0x00000001u;

struct FilterState {
    uint8_t swallowedMouseButtons = 0;  // bit 0..7 对应 DIMOFS_BUTTON0..7 在面板内吞掉的按下状态
    uint8_t swallowedKeys[256]{};       // scan code 0..255 在面板内吞掉的按下状态

    void reset() {
        swallowedMouseButtons = 0;
        std::memset(swallowedKeys, 0, sizeof(swallowedKeys));
    }

    // 过滤 GetDeviceState 输出缓冲（先由调用方调原函数填充，再按需清空）
    static void filterMouseState(uint32_t cbData, void* data, bool blockMouse) {
        if (!blockMouse || !data) return;
        if (cbData == 16 || cbData == 20) std::memset(data, 0, cbData);
    }

    static void filterKeyboardState(uint32_t cbData, void* data, bool panelVisible, bool blockKeyboard) {
        if (!data || cbData != 256) return;
        auto* keys = static_cast<uint8_t*>(data);
        if (blockKeyboard) {
            std::memset(keys, 0, 256);
        } else if (panelVisible) {
            keys[kDikEscape] = 0;
        }
    }

    // 过滤鼠标 GetDeviceData 事件数组（先由调用方调原函数排空驱动缓冲），返回保留条数
    uint32_t filterMouseData(ObjectData* items, uint32_t count, bool blockMouse, bool peek) {
        if (!items || count == 0) return 0;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const ObjectData& ev = items[i];
            if (ev.dwOfs >= kDimofsButton0 && ev.dwOfs <= kDimofsButton7) {
                const uint8_t bit = static_cast<uint8_t>(1u << (ev.dwOfs - kDimofsButton0));
                const bool isDown = (ev.dwData & 0x80u) != 0;
                if (blockMouse) {
                    if (isDown) {
                        if (!peek) swallowedMouseButtons |= bit;
                        continue;  // 吞掉面板内按下
                    }
                    if (swallowedMouseButtons & bit) {
                        if (!peek) swallowedMouseButtons &= static_cast<uint8_t>(~bit);
                        continue;  // 吞掉对应的面板内抬起
                    }
                    // 面板外按下、拖进面板才松手 → 放行抬起，防止人物卡在持续移动状态
                    items[kept++] = ev;
                    continue;
                }
                if (!isDown && (swallowedMouseButtons & bit)) {
                    if (!peek) swallowedMouseButtons &= static_cast<uint8_t>(~bit);
                    continue;  // 面板内按下、拖出面板松手 → 游戏未见按下，不补发孤立抬起
                }
                items[kept++] = ev;
                continue;
            }
            if (blockMouse) {
                // 滚轮 (DIMOFS_Z=8) 及其他轴事件在面板上直接吞掉
                continue;
            }
            items[kept++] = ev;
        }
        return kept;
    }

    // 过滤键盘 GetDeviceData 事件数组，返回保留条数
    uint32_t filterKeyboardData(ObjectData* items, uint32_t count, bool panelVisible, bool blockKeyboard,
                                bool peek) {
        if (!items || count == 0) return 0;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const ObjectData& ev = items[i];
            if (ev.dwOfs >= 256) {
                if (!blockKeyboard) items[kept++] = ev;
                continue;
            }
            const bool isDown = (ev.dwData & 0x80u) != 0;
            const bool blockThis = blockKeyboard || (panelVisible && ev.dwOfs == kDikEscape);
            if (blockThis) {
                if (isDown) {
                    if (!peek) swallowedKeys[ev.dwOfs] = 1;
                    continue;
                }
                if (swallowedKeys[ev.dwOfs]) {
                    if (!peek) swallowedKeys[ev.dwOfs] = 0;
                    continue;
                }
                // 面板打开前已按住的键在面板打开后松开 → 放行抬起，避免游戏卡住按键
                items[kept++] = ev;
                continue;
            }
            if (!isDown && swallowedKeys[ev.dwOfs]) {
                if (!peek) swallowedKeys[ev.dwOfs] = 0;
                continue;
            }
            items[kept++] = ev;
        }
        return kept;
    }
};

}  // namespace gdia::overlay::dinput
