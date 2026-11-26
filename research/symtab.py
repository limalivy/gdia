from pe import PE

TARGETS = [
    ('SaveManager::DirectWrite', '?DirectWrite@SaveManager@GAME@@'),
    ('SaveManager::AddJob', '?AddJob@SaveManager@GAME@@'),
    ('SaveManager::DirectRead', '?DirectRead@SaveManager@GAME@@'),
    ('SaveManager::WaitForCompletion', '?WaitForCompletion@SaveManager@GAME@@'),
    ('FOWManager::Write', '?Write@FOWManager@GAME@@'),
    ('FOWManager::Read', '?Read@FOWManager@GAME@@'),
    ('IOStreamWrite::ctor', '??0IOStreamWrite@GAME@@'),
    ('IOStreamWrite::Shutdown', '?Shutdown@IOStreamWrite@GAME@@'),
    ('IOAtomicWrite::ctor', '??0IOAtomicWrite@GAME@@'),
    ('IOAtomicWrite::Shutdown', '?Shutdown@IOAtomicWrite@GAME@@'),
    ('GameEngine::SaveGame', '?SaveGame@GameEngine@GAME@@'),
    ('GameEngine::AutoSave', '?AutoSave@GameEngine@GAME@@'),
    ('GameEngine::GetFullSaveFolder', '?GetFullSaveFolder@GameEngine@GAME@@'),
    ('GameEngine::SaveTransferStash', '?SaveTransferStash@GameEngine@GAME@@'),
    ('GameEngine::SaveFormulas', '?SaveFormulas@GameEngine@GAME@@'),
    ('GameEngine::SaveTransmutes', '?SaveTransmutes@GameEngine@GAME@@'),
    ('GameEngine::SaveReagents', '?SaveReagents@GameEngine@GAME@@'),
    ('GameEngine::SavePotionUnlocks', '?SavePotionUnlocks@GameEngine@GAME@@'),
    ('GameEngine::SaveSurvivalScore', '?SaveSurvivalScore@GameEngine@GAME@@'),
    ('Player::ForceSave', '?ForceSave@Player@GAME@@'),
    ('Player::AutoSave', '?AutoSave@Player@GAME@@'),
    ('Player::SaveFOW', '?SaveFOW@Player@GAME@@'),
    ('Player::SaveNewFormatData', '?SaveNewFormatData@Player@GAME@@'),
    ('Player::SaveQuestStatesToFile', '?SaveQuestStatesToFile@Player@GAME@@'),
    ('GameEngine::LoadQuestStatesFromFile', '?LoadQuestStatesFromFile@GameEngine@GAME@@'),
    ('Engine::GetSavePath', '?GetSavePath@Engine@GAME@@'),
    ('Engine::GetAtomicCommit', '?GetAtomicCommit@Engine@GAME@@'),
    ('Engine::SetSavePath', '?SetSavePath@Engine@GAME@@'),
]

ROOT = r'C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn'
for arch in ('x86', 'x64'):
    for mod in ('Engine', 'Game'):
        path = f'{ROOT}\\{"" if arch == "x86" else arch + chr(92)}{mod}.dll'
        try:
            pe = PE(path)
        except Exception as e:
            print('skip', path, e)
            continue
        ex = [(n, r) for n, r, o in pe.exports() if n]
        print(f'== {arch} {mod}.dll base={pe.image_base:#x}')
        for label, prefix in TARGETS:
            hits = [r for n, r in ex if n.startswith(prefix)]
            if hits:
                print(f'   {label:38s} RVA {hits[0]:#08x}')
