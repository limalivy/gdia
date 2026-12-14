#pragma once
// 游戏符号解析与预检：kSymbols 表 + GetUIDisplayText/GetBitmap 的 vtable 探测。
// 全项目只有这里出现“修饰名 / 回退 RVA / vtable 槽位”。
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace gdia {
namespace game {

// slot 是 void**：GetProcAddress 返回 void*，C++ 不允许 void* 隐式转函数指针，
// 所以统一按地址写回（Win64 上函数指针与数据指针同宽）。
struct SymDef {
    const char* module;
    const char* name;
    uint32_t rva;     // 导出名没了时的回退地址（0 = 不猜）
    bool required;    // 缺了就不注入
    void** slot;
    bool data = false;
};

// 按 kSymbols 解析全部符号 + 文本/图标实现；返回核心链是否齐全
bool resolveSymbols();

// 版本指纹 + 必需符号 + 地址自检：任何一项不过就完全不注入
bool preflight();

// 判断当前游戏物品是否属于装备类或可装备遗物类。
bool isEquipment(const void* item);
// 严格判断是否为 GAME::ItemEquipment 子类（装备过滤仅作用于装备，不碰遗物/消耗品/蓝图/镶嵌物）。
bool isItemEquipment(const void* item);
// 严格判断是否为 GAME::WeaponArmor_Shield 子类（盾牌专属属性查询）。
bool isWeaponShield(const void* item);
bool groundPickupSymbolsReady();
bool lootFilterSymbolsReady();
bool isSinglePlayer();
void removeCharacterItem(uint32_t characterId, uint32_t itemId);

// 活对象 vtable 里的槽位（-1 = 没找到）。首次命中后缓存，后续 O(1)。
int displayTextSlot(void* item);
int bitmapSlot(void* item);
int bitmapNameSlot(void* item);

// 只读元数据视图（供离线 ABI 测试核对符号表、导出列表与模块指纹完整性）
const SymDef* symbolTable(size_t* countOut);
const char* const* displayTextExports(size_t* countOut);
const char* const* bitmapExports(size_t* countOut);
const char* const* bitmapNameExports(size_t* countOut);

}  // namespace game
}  // namespace gdia
