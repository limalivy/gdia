// 只在独立测试进程中构造边界快照、历史以及文件拒写，不向 DLL 增加测试入口。
#include "core/library.h"
#include "platform/store.cpp"
#include <fstream>
#include <future>

using namespace gdia;

void check(bool ok, const char* message);

static void openLocal(const std::string& dir, std::vector<ItemRecord>& rows) {
    CreateDirectoryW(toWidePath(dir).c_str(), nullptr);
    check(storeInit(prepareStore(dir, GameCloudState::Disabled)), "打开临时本地库");
    rows.clear();
    storeLoadAll(rows);
}

void testStorage(const std::string& root) {
    std::vector<ItemRecord> rows;
    ItemRecord item;
    item.baseRecord = "records/items/test/gear.dbr";
    item.stackSize = 1;
    item.seed = 42;
    openLocal(root + "\\query", rows);
    {
        ItemRecord current = item, foreign = item;
        current.id = 1;
        foreign.id = 2;
        foreign.mod = "other";
        foreign.lines = {{3, "foreign"}};
        auto makeItems = [&]() -> ItemList {
            return {std::make_shared<ItemRecord>(current), std::make_shared<ItemRecord>(foreign)};
        };
        check(descRebuild(makeItems(), "initial"), "创建混合来源描述库");
        DescQueryParams params;
        DescQueryIdsResult result;
        check(descQueryIds(params, result) && result.ids.size() == 2, "默认查询包含未知等级");
        params.levelMin = 1;
        check(descQueryIds(params, result) && result.ids.empty(), "显式设限排除未知等级");
        current.lines = {{3, "new"}};
        current.level = 99;
        foreign.lines.clear();
        check(descRebuild(makeItems(), "", true), "部分刷新当前来源");
        std::unique_lock<std::mutex> busy(g_queryExecMu);
        auto work = std::async(std::launch::async, [] {
            std::vector<DescQueryRow> page;
            std::vector<TextLine> lines;
            return descFetchRows({1}, page) && page.size() == 1 && page.front().level == 99 &&
                   descLoadLines(2, lines) && lines.size() == 1 && lines.front().text == "foreign";
        });
        check(work.wait_for(std::chrono::seconds(3)) == std::future_status::ready && work.get(),
              "长查询期间独立点查，保留未刷新来源的旧详情");
    }
    storeShutdown();
    openLocal(root + "\\return", rows);
    check(storeAppend(item) == 1 && storeCanRemove(1), "本地入库后只读前置校验通过");
    check(GetFileAttributesW(toWidePath(root + "\\return\\return.pending").c_str()) == INVALID_FILE_ATTRIBUTES,
          "纯内存取回绝不创建 return.pending");
    // 即使磁盘残留旧版或损坏的 return.pending，重启后也完全无视并保持可写
    {
        std::ofstream legacyPending(root + "\\return\\return.pending", std::ios::binary | std::ios::trunc);
        legacyPending << "LEGACY_CORRUPT_RETURN_PENDING";
    }
    storeShutdown();
    openLocal(root + "\\return", rows);
    check(rows.size() == 1 && storeWritable() && storeCanRemove(1), "重启后完全无视旧版 return.pending 且保持可写");
    storeShutdown();

    openLocal(root + "\\size", rows);
    std::vector<uint8_t> raw;
    item.id = 0;
    item.prefixRecord = "records/items/test/prefix.dbr";
    item.suffixRecord = "records/items/test/suffix.dbr";
    check(encodeCompactPayload(item, raw), "编码样例装备");
    {
        static_assert(lib::kMaxItems == 500000, "库存容量保持 50 万件");
        CompactPayloadTable sample;
        sample.slots.reserve(lib::kMaxItems);
        sample.arena.reserve(lib::kMaxItems * raw.size());
        for (uint32_t id = 1; id <= lib::kMaxItems; ++id)
            sample.appendRaw(id, raw.data(), static_cast<uint16_t>(raw.size()), computeFramePayCrc(id, raw));
        const auto bytes = buildGsv2SnapshotFromTable(sample, lib::kMaxItems + 1, storeVaultId(), 1, 1);
        const auto parsed = parseGsv2File(bytes);
        check(bytes.size() <= steam_cloud::kMaxBytes && parsed.exactComplete &&
              parsed.items.size() == lib::kMaxItems && parsed.maxItemId == lib::kMaxItems,
              "50 万件合成样例主档完整编解码");
        printf("50 万件合成样例的主档实际体积 %zu 字节\n", bytes.size());
    }
    // 用长字段放大单件体积，在一次合并内建立接近 100 MiB 的可读主档。
    item.prefixRecord = item.suffixRecord = item.modifierRecord = item.relicBonus =
        item.enchantmentRecord = item.materiaRecord = item.transmuteRecord =
        item.ascendant1 = item.ascendant2 = std::string(245, 'a');
    check(encodeCompactPayload(item, raw), "编码极端长字段装备");
    const uint32_t count = (steam_cloud::kMaxBytes - 2 * kGsv2AnchorSize) / (raw.size() + kFrameOverhead);
    for (uint32_t i = 1; i <= count; ++i) g_walItems[i] = raw;
    g_nextId = count + 1;
    check(storeCheckpointNow(), "写入临界主档");
    const size_t space = steam_cloud::kMaxBytes - 2 * kGsv2AnchorSize - count * (raw.size() + kFrameOverhead);
    check(space > kFrameOverhead + 1, "临界样例仍能容纳小帧");
    const size_t exact = space - kFrameOverhead;
    check(fitsNextSnapshot(exact - 1) && fitsNextSnapshot(exact) && !fitsNextSnapshot(exact + 1),
          "主档字节上限前一字节、恰好等于上限、超过一字节");
    check(!storeAppend(item), "拒绝会产生不可读主档的新增");
    check(storeRemove(1) && storeAppend(item) == count + 1 && storeCheckpointNow(), "释放空间后可再次入库");
    storeShutdown();
    openLocal(root + "\\size", rows);
    check(rows.size() == count && storeWritable(), "临界合并后仍可重启");
    storeShutdown();
}

std::string makeHistory(const ItemRecord& replacement) {
    std::vector<uint8_t> raw;
    check(encodeCompactPayload(replacement, raw), "编码同号历史装备");
    const auto bytes = buildGsv2Snapshot({{1, raw}}, 2, storeVaultId(), g_generation, generateRandom64());
    StoreVaultSummary sum{};
    sum.valid = true;
    sum.totalCount = 1;
    sum.normalCount = replacement.hardcore ? 0 : 1;
    sum.hardcoreCount = replacement.hardcore ? 1 : 0;
    sum.vaultId = storeVaultId();
    sum.generation = g_generation;
    sum.nextId = 2;
    std::string id;
    check(archiveHistorySnapshot("test", "同号历史", bytes, {}, sum, id), "创建同库历史");
    return id;
}
