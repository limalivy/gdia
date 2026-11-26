from pe import PE

TARGETS = [
    ('Engine.dll', 'SaveManager::DirectWrite', 0x105320),
    ('Engine.dll', 'SaveManager::AddJob', 0x1050e0),
    ('Engine.dll', 'SaveManager::DirectRead', 0x1054c0),
    ('Engine.dll', 'SaveManager::SetEnabled', 0x1050d0),
    ('Engine.dll', 'SaveManager::WaitForCompletion', 0x1052d0),
    ('Engine.dll', 'SaveManager::atomic-job Execute', 0x105700),
    ('Engine.dll', 'atomic writer (internal)', 0x281ba0),
    ('Engine.dll', 'FOWManager::Write', 0x8ce10),
    ('Engine.dll', 'IOStreamWrite::Shutdown', 0xee100),
    ('Engine.dll', 'IOAtomicWrite::Shutdown', 0xec970),
    ('Game.dll', 'GameEngine::SaveGame', 0x2d9930),
    ('Game.dll', 'GameEngine::AutoSave', 0x2e2fe0),
    ('Game.dll', 'GameEngine::SaveTransferStash', 0x2d9960),
    ('Game.dll', 'GameEngine::SaveFormulas', 0x2d9ba0),
    ('Game.dll', 'GameEngine::SaveTransmutes', 0x2d9a80),
    ('Game.dll', 'GameEngine::SaveReagents', 0x2d9d00),
    ('Game.dll', 'GameEngine::SavePotionUnlocks', 0x2da990),
    ('Game.dll', 'GameEngine::SaveSurvivalScore', 0x2f81c0),
    ('Game.dll', 'Player::ForceSave', 0x3d6030),
    ('Game.dll', 'Player::AutoSave', 0x3e2820),
    ('Game.dll', 'Player::SaveFOW', 0x3e5710),
    ('Game.dll', 'Player::SaveNewFormatData', 0x3dba00),
    ('Game.dll', 'Player::SaveQuestStatesToFile', 0x3e3a20),
]

ROOT = r'C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\x64'
cache = {}
for mod, label, rva in TARGETS:
    if mod not in cache:
        cache[mod] = PE(f'{ROOT}\\{mod}')
    pe = cache[mod]
    off = pe.rva2off(rva)
    raw = pe.data[off:off + 24]
    print(f'{mod:10s} {label:34s} RVA 0x{rva:06x} VA 0x{pe.image_base + rva:X}  {raw.hex(" ")}')
