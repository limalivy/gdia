#pragma once
// 游戏符号解析、预检、主虚表初始化求槽、单次 RTTI 分类与能力位图。
// 全部游戏/引擎修饰名均集中于 symbols.cpp，版本指纹与布局常量集中于 game/abi/version_spec.h。
#include <cstddef>
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "game/abi/version_spec.h"

namespace gdia {
namespace game {

// slot 是 void**：GetProcAddress 返回 void*，C++ 不允许 void* 隐式转函数指针，
// 所以统一按地址写回（Win64 上函数指针与数据指针同宽）。
struct SymDef {
    const char* module;
    const char* name;
    uint32_t rva;     // 必须为 0（禁止硬编码跨版本过期的 RVA 回退）
    bool required;    // 缺了就不注入
    void** slot;
    bool data = false;
};

// 单次有界 RTTI 分类结果：明确区分“未知（符号缺失或对象无效）”与“确认不属于该类”。
struct ItemTypeInfo {
    bool known = false;
    bool isEquipment = false;
    bool isArtifact = false;
    bool isShield = false;
};

// 按 kSymbols 解析全部符号并完成 ItemEquipment 主表初始化求槽；返回核心链是否齐全
bool resolveSymbols();

// 版本指纹 + 必需符号 + 主虚表锚定自检：任何必需项不过就完全不注入
bool preflight();

// 当前运行时已验证可用的细粒度能力位图（见 abi::Capability）
uint32_t capabilities();
bool hasCapability(uint32_t capMask);
// 仅用于离线单测：强制屏蔽指定能力位以测试降级行为（0 = 不屏蔽）
void setDisabledCapabilitiesForTest(uint32_t mask);

// 单次有界 RTTI 父链分类（替代原先 3 套重复遍历）
ItemTypeInfo classifyItem(const void* item);
bool isEquipment(const void* item);      // ItemEquipment 或 ItemArtifact（入库准入）
bool isItemEquipment(const void* item);  // 严格 ItemEquipment 子类（装备过滤）
bool isWeaponShield(const void* item);   // 严格 WeaponArmor_Shield 子类

bool groundPickupSymbolsReady();
bool lootFilterSymbolsReady();
bool isSinglePlayer();
void removeCharacterItem(uint32_t characterId, uint32_t itemId);

// 初始化阶段从 ItemEquipment 主虚表求得的槽位（-1 = 不可用）；运行期 O(1) 无扫描，
// 调用时仍通过传入物品自己的主虚表动态分派。
int displayTextSlot();
int bitmapNameSlot();
// 纯算法入口（供离线单测验证唯一命中、ICF 碰撞拒绝与越界保护）
int findUniqueSlotInVtable(void* const* vtable, int maxSlots, const void* targetFn);

// 只读元数据视图（供离线 ABI 测试与校验工具核对符号表完整性）
const SymDef* symbolTable(size_t* countOut);

}  // namespace game
}  // namespace gdia
