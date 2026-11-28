#include "core/store_port.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

namespace {

using gdia::steam_cloud::Status;
Status steamStatus = Status::Ready;
uint64_t steamAccount = 76561198000000001ULL;
int connects = 0;
int writes = 0;
bool readFails = false;
bool writeFails = false;
bool steamEnabled = true;
std::vector<uint8_t> steamFile;

void require(bool condition, const char* message) {
    if (condition) return;
    fprintf(stderr, "Steam 装备库测试失败：%s\n", message);
    std::exit(1);
}

void createDir(const std::string& path) {
    require(CreateDirectoryA(path.c_str(), nullptr), "创建测试目录");
}

bool exists(const std::string& path) {
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::vector<uint8_t> fileBytes(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "读取测试文件");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

gdia::ItemRecord item(const char* record) {
    gdia::ItemRecord r;
    r.baseRecord = record;
    r.stackSize = 1;
    return r;
}

bool openStore(const std::string& root, bool gameCloud, std::vector<gdia::ItemRecord>& items) {
    const auto dir = gdia::prepareStore(root, gameCloud);
    const bool opened = gdia::storeInit(dir);
    gdia::storeLoadAll(items);
    return opened;
}

}  // namespace

namespace gdia {

void logf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stdout, format, args);
    va_end(args);
    fputc('\n', stdout);
}

namespace steam_cloud {

Status connect(uint64_t& account) {
    ++connects;
    account = steamAccount;
    return steamStatus;
}

bool enabled() { return steamEnabled; }

bool read(std::vector<uint8_t>& bytes) {
    bytes = steamFile;
    return !readFails;
}

bool write(const std::vector<uint8_t>& bytes) {
    ++writes;
    if (writeFails) return false;
    steamFile = bytes;
    return true;
}

}  // namespace steam_cloud
}  // namespace gdia

int main(int argc, char** argv) {
    require(argc == 2, "需要指定测试产物目录");
    const std::string root = std::string(argv[1]) + "\\steam-store-" +
                             std::to_string(GetCurrentProcessId()) + "-" +
                             std::to_string(GetTickCount64());
    createDir(root);
    const auto legacyPath = root + "\\items.gsv";
    std::vector<gdia::ItemRecord> items;

    require(openStore(root, false, items) && connects == 0, "游戏关闭云存档时跳过 Steam");
    auto legacy = item("records/items/test/legacy.dbr");
    require(gdia::storeAppend(legacy) == 1, "旧本地库入库");

    auto pickup = item("records/items/test/ground-pickup.dbr");
    pickup.cloudId = "pickup:{01234567-89AB-CDEF-0123-456789ABCDEF}";
    pickup.hardcore = true;
    pickup.seed = 1234;
    pickup.materiaRecord = "records/items/test/component.dbr";
    gdia::ItemRecord recovered;
    require(gdia::storeReadPickup(recovered) == gdia::PickupFile::Missing &&
                gdia::storeStagePickup(pickup) && !gdia::storeStagePickup(pickup),
            "地面拾取先写独立副本，已有副本时拒绝再次写入");
    require(openStore(root, false, items) && items.size() == 1 &&
                gdia::storeReadPickup(recovered) == gdia::PickupFile::Readable &&
                recovered.id == 0 && recovered.baseRecord == pickup.baseRecord &&
                recovered.cloudId == pickup.cloudId && recovered.hardcore &&
                recovered.seed == pickup.seed && recovered.materiaRecord == pickup.materiaRecord,
            "重启可读取本地恢复副本，装备属性完整，正式库仍只有旧物品");
    require(gdia::storeClearPickup() && gdia::storeReadPickup(recovered) == gdia::PickupFile::Missing,
            "可以清理本地恢复副本");
    const auto localPickupPath = root + "\\pickup.pending";
    { std::ofstream(localPickupPath, std::ios::binary); }
    require(gdia::storeReadPickup(recovered) == gdia::PickupFile::Unreadable &&
                !gdia::storeStagePickup(pickup) && gdia::storeClearPickup(),
            "损坏的恢复副本可以识别并拒绝覆盖");

    require(openStore(root, true, items) && gdia::storeUsesSteam() && gdia::storeWritable(),
            "云库首次打开");
    const auto legacyBytes = fileBytes(legacyPath);
    const auto backupPath = gdia::storePath();
    require(writes == 1 && steamFile == legacyBytes && fileBytes(backupPath) == steamFile &&
                items.size() == 1 && items[0].baseRecord == legacy.baseRecord,
            "无 Steam 文件时导入旧库并保留本地原件");

    steamEnabled = false;
    require(!gdia::storeStagePickup(pickup), "Steam 关闭时保留角色身上的装备");
    steamEnabled = true;
    require(gdia::storeStagePickup(pickup) && !exists(localPickupPath), "拾取副本按 Steam 账号隔离");
    writeFails = true;
    require(gdia::storeAppend(pickup) == 0 && steamFile == legacyBytes &&
                fileBytes(backupPath) == legacyBytes &&
                gdia::storeReadPickup(recovered) == gdia::PickupFile::Readable &&
                recovered.cloudId == pickup.cloudId,
            "Steam 入库失败保留已接受的 Steam 库与本机拾取恢复副本");
    writeFails = false;
    auto captured = recovered;
    require(gdia::storeAppend(captured) == 2, "从恢复副本重试入库后 ID 连续");
    const auto withCapture = steamFile;
    require(openStore(root, true, items) && items.size() == 2 &&
                gdia::storeReadPickup(recovered) == gdia::PickupFile::Readable &&
                items[1].cloudId == recovered.cloudId && gdia::storeClearPickup() &&
                steamFile == withCapture,
            "正式入库后重启可用拾取标识匹配同一件装备，清理副本不会改动 Steam 库");

    steamEnabled = false;
    require(!gdia::storeBeginReturn(captured.id) && gdia::storeWritable(), "Steam 关闭时拒绝开始取回");
    steamEnabled = true;
    require(gdia::storeBeginReturn(captured.id) && !gdia::storeWritable(), "先落盘取回记录");
    writeFails = true;
    require(!gdia::storeRemove(captured.id) && steamFile == withCapture && !gdia::storeWritable(),
            "取回提交失败时保留库并锁定其他操作");
    writeFails = false;
    require(gdia::storeRemove(captured.id), "同一会话只补交清块");
    gdia::storeFinishReturn();
    require(gdia::storeWritable() && gdia::storeLoadAll(items) == 1 && items[0].id == legacy.id,
            "补交后清理取回记录");

    auto interrupted = item("records/items/test/interrupted.dbr");
    require(gdia::storeAppend(interrupted) == 3 && gdia::storeBeginReturn(interrupted.id),
            "记录下一次取回意图");
    const int writesBeforeRestart = writes;
    require(openStore(root, true, items) && items.size() == 2 &&
                gdia::storeInterruptedReturn() == interrupted.id && !gdia::storeWritable() &&
                writes == writesBeforeRestart,
            "未确认取回重启后禁止重复投递");

    const auto peerRoot = root + "\\peer";
    createDir(peerRoot);
    require(openStore(peerRoot, false, items), "准备 Steam 冲突解决后选中的另一份库");
    auto peer = item("records/items/test/peer.dbr");
    require(gdia::storeAppend(peer) == 1 && gdia::storeAppend(peer) == 2 && gdia::storeAppend(peer) == 3,
            "构造同 ID 不同装备的另一份库");
    const auto selected = fileBytes(gdia::storePath());
    steamFile = selected;

    const std::string accountDir = root + "\\steam\\" + std::to_string(steamAccount);
    createDir(accountDir + "\\icons");
    const auto oldDesc = accountDir + "\\items.desc.db";
    const auto oldIcon = accountDir + "\\icons\\3.icon";
    { std::ofstream(oldDesc) << "stale"; }
    { std::ofstream(oldIcon) << "stale"; }
    require(openStore(root, true, items) && gdia::storeWritable() && items.size() == 3 &&
                items[2].baseRecord == peer.baseRecord && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected && fileBytes(legacyPath) == legacyBytes,
            "以 Steam 已选副本为准，不覆盖它也不继承旧取回记录");
    require(!exists(oldDesc) && !exists(oldIcon), "Steam 副本不同后清理过期描述和图标");

    steamFile = selected;
    steamFile[70] ^= 0x80;
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected,
            "损坏的 Steam 副本不覆盖本地备份");
    steamFile.clear();
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected,
            "Steam 文件丢失时保留备份，不重新导入旧库");
    readFails = true;
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart,
            "Steam 读取失败时暂停装备操作");
    readFails = false;

    ++steamAccount;
    require(openStore(root, true, items) && gdia::storeWritable() && items.empty() &&
                writes == writesBeforeRestart,
            "另一个 Steam 账号不会导入已归属首个账号的旧库");
    steamStatus = Status::Disabled;
    require(openStore(root, true, items) && !gdia::storeUsesSteam() &&
                items.size() == 1 && items[0].baseRecord == legacy.baseRecord,
            "Steam 客户端关闭云存档且没有云库历史时使用本地库");
    --steamAccount;
    steamFile = selected;
    require(openStore(root, true, items) && gdia::storeUsesSteam() && !gdia::storeWritable() &&
                !gdia::storeRemove(3) && items.size() == 3 && writes == writesBeforeRestart,
            "Steam 客户端关闭云存档时保留既有云库为只读，避免回退到旧库");
    steamStatus = Status::Unavailable;
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart,
            "Steam 接口无法访问时不切换到可写本地库");
    puts("Steam 装备库离线测试通过");
}
