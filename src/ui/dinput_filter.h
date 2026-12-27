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
    uint8_t swallowedMouseButtons = 0;       // bit 0..7 对应 GetDeviceData 面板内吞掉的按下状态
    uint8_t swallowedKeys[256]{};            // scan code 0..255 在 GetDeviceData 面板内吞掉的按下状态
    uint8_t swallowedStateMouseButtons = 0;  // bit 0..7 对应 GetDeviceState 面板内吞掉且尚未物理松开的按键
    uint8_t swallowedStateKeys[256]{};       // scan code 0..255 在 GetDeviceState 面板内吞掉且尚未物理松开的按键

    void reset() {
        swallowedMouseButtons = 0;
        swallowedStateMouseButtons = 0;
        std::memset(swallowedKeys, 0, sizeof(swallowedKeys));
        std::memset(swallowedStateKeys, 0, sizeof(swallowedStateKeys));
    }

    // 过滤 GetDeviceState 输出缓冲（先由调用方调原函数填充，再按需清空；长按键持续屏蔽至物理松开，I02）
    void filterMouseState(uint32_t cbData, void* data, bool blockMouse) {
        if (!data || (cbData != 16 && cbData != 20)) return;
        auto* raw = static_cast<uint8_t*>(data);
        const uint32_t btnCount = (cbData == 20) ? 8u : 4u;
        uint8_t* btns = raw + 12;
        if (blockMouse) {
            for (uint32_t i = 0; i < btnCount; ++i) {
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                if (btns[i] & 0x80u) swallowedStateMouseButtons |= bit;
                else swallowedStateMouseButtons &= static_cast<uint8_t>(~bit);
            }
            std::memset(raw, 0, cbData);
            return;
        }
        for (uint32_t i = 0; i < btnCount; ++i) {
            const uint8_t bit = static_cast<uint8_t>(1u << i);
            if (btns[i] & 0x80u) {
                if (swallowedStateMouseButtons & bit) btns[i] = 0;
            } else {
                swallowedStateMouseButtons &= static_cast<uint8_t>(~bit);
            }
        }
    }

    void filterKeyboardState(uint32_t cbData, void* data, bool panelVisible, bool blockKeyboard) {
        if (!data || cbData != 256) return;
        auto* keys = static_cast<uint8_t*>(data);
        for (uint32_t k = 0; k < 256; ++k) {
            const bool down = (keys[k] & 0x80u) != 0;
            const bool blockThis = blockKeyboard || (panelVisible && k == kDikEscape);
            if (!down) {
                swallowedStateKeys[k] = 0;
                continue;
            }
            if (blockThis) {
                swallowedStateKeys[k] = 1;
                keys[k] = 0;
            } else if (swallowedStateKeys[k]) {
                // 面板关闭但物理键尚未松开：继续屏蔽直至首次观测到物理抬起（I02）
                keys[k] = 0;
            }
        }
    }

    // 过滤鼠标 GetDeviceData 事件数组（先由调用方调原函数排空驱动缓冲），返回保留条数；
    // PEEK 在局部状态副本上完整模拟本批次，确保预读与正式消费返回完全一致（I02）
    uint32_t filterMouseData(ObjectData* items, uint32_t count, bool blockMouse, bool peek) {
        if (!items || count == 0) return 0;
        uint8_t localSwallowed = swallowedMouseButtons;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const ObjectData& ev = items[i];
            if (ev.dwOfs >= kDimofsButton0 && ev.dwOfs <= kDimofsButton7) {
                const uint8_t bit = static_cast<uint8_t>(1u << (ev.dwOfs - kDimofsButton0));
                const bool isDown = (ev.dwData & 0x80u) != 0;
                if (blockMouse) {
                    if (isDown) {
                        localSwallowed |= bit;
                        continue;  // 吞掉面板内按下
                    }
                    if (localSwallowed & bit) {
                        localSwallowed &= static_cast<uint8_t>(~bit);
                        continue;  // 吞掉对应的面板内抬起
                    }
                    // 面板外按下、拖进面板才松手 → 放行抬起，防止人物卡在持续移动状态
                    items[kept++] = ev;
                    continue;
                }
                if (!isDown && (localSwallowed & bit)) {
                    localSwallowed &= static_cast<uint8_t>(~bit);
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
        if (!peek) swallowedMouseButtons = localSwallowed;
        return kept;
    }

    // 过滤键盘 GetDeviceData 事件数组，返回保留条数（PEEK 同样在局部副本上模拟本批次，I02）
    uint32_t filterKeyboardData(ObjectData* items, uint32_t count, bool panelVisible, bool blockKeyboard,
                                bool peek) {
        if (!items || count == 0) return 0;
        uint8_t localSwallowed[256];
        std::memcpy(localSwallowed, swallowedKeys, sizeof(localSwallowed));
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
                    localSwallowed[ev.dwOfs] = 1;
                    continue;
                }
                if (localSwallowed[ev.dwOfs]) {
                    localSwallowed[ev.dwOfs] = 0;
                    continue;
                }
                // 面板打开前已按住的键在面板打开后松开 → 放行抬起，避免游戏卡住按键
                items[kept++] = ev;
                continue;
            }
            if (!isDown && localSwallowed[ev.dwOfs]) {
                localSwallowed[ev.dwOfs] = 0;
                continue;
            }
            items[kept++] = ev;
        }
        if (!peek) std::memcpy(swallowedKeys, localSwallowed, sizeof(swallowedKeys));
        return kept;
    }
};

}  // namespace gdia::overlay::dinput
