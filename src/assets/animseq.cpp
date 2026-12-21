#include "pch.h"
#include "assets.h"
#include "public/studio.h"

#define ASEQ_DEPENDENCY_MIN_STR_LEN 4

enum AseqDependencyType_e : uint8_t
{
    ASEQ_DEP_GENERIC,
    ASEQ_DEP_MODEL,
    ASEQ_DEP_SETTINGS,

    ASEQ_DEP_COUNT // Not a type!
};

// Unnamed assets are exported as "<type>/0x<guid>"; hashing that string would name
// an asset that does not exist.
static PakGuid_t AnimSeq_GuidFromDependencyName(const char* const dependency)
{
    const char* const slash = strrchr(dependency, '/');
    const char* const tail = slash ? slash + 1 : dependency;

    // Exporters drop leading zeros, so accept 1-16 digits.
    const size_t digits = tail[0] == '0' && (tail[1] == 'x' || tail[1] == 'X') ? strlen(tail + 2) : 0;
    if (digits >= 1 && digits <= 16 && strspn(tail + 2, "0123456789abcdefABCDEF") == digits)
        return strtoull(tail + 2, nullptr, 16);

    return RTech::StringToGuid(dependency);
}

static AseqDependencyType_e AnimSeq_ClassifyDependency(const char* const dependency)
{
    const uint32_t ident = (dependency[2] << 16) + (dependency[1] << 8) + dependency[0];

    switch (ident)
    {
    case 'tes': // set (settings).
        return ASEQ_DEP_SETTINGS;
    case 'ldm': // mdl (models).
        return ASEQ_DEP_MODEL;
    default: // aseq, efct, etc...
        return ASEQ_DEP_GENERIC;
    }
}

static void AnimSeq_ClassifyAndAddDependency(const char* const dependency, std::set<PakGuid_t>(&dependencies)[ASEQ_DEP_COUNT])
{
    dependencies[AnimSeq_ClassifyDependency(dependency)].insert(AnimSeq_GuidFromDependencyName(dependency));
}

// This parses all dependencies from the animation data itself, currently the
// data only exists in animation sequence events.
static void AnimSeq_ParseDependenciesFromData(const uint8_t* const data, std::set<PakGuid_t>(&dependencies)[ASEQ_DEP_COUNT])
{
    const mstudioseqdesc_t& seqdesc = *reinterpret_cast<const mstudioseqdesc_t*>(data);

    for (int i = 0; i < seqdesc.numevents; i++)
    {
        const mstudioevent_t* const event = seqdesc.pEvent(i);
        const char* const depStart = strchr(event->options, '@');

        if (!depStart || *(depStart + 1) == '\0')
            continue; // '@' not found or nothing after '@'.

        const char* start = strchr(depStart + 1, ' ');

        if (!start || *(start + 1) == '\0')
            continue; // Start of asset name not found or empty.

        // Advance over the ' ' so it point directly at the
        // start of the asset name.
        start++;

        const char* end = strchr(start, ' ');
        if (!end)
            end = event->options + strlen(event->options);

        const size_t nameLen = (end - start);

        if (nameLen < ASEQ_DEPENDENCY_MIN_STR_LEN)
        {
            Warning("Embedded animation sequence dependency #%i has a name that is too short! [%zu < %zu]\n", 
                i, nameLen, (size_t)ASEQ_DEPENDENCY_MIN_STR_LEN);
            continue; // Invalid dependency name.
        }

        char stack[256];
        memcpy(stack, start, nameLen);

        stack[nameLen] = '\0';
        AnimSeq_ClassifyAndAddDependency(stack, dependencies);
    }
}

// This parses all dependencies from a metadata file alongside the animation
// file. If a sequence relies on another sequence, it must be added in this
// metadata file in order for the game to precache it on time.
static void AnimSeq_ParseDependenciesFromMap(CPakFileBuilder* const pak, const char* const assetPath,
    std::set<PakGuid_t>(&dependencies)[ASEQ_DEP_COUNT])
{
    const std::string metaFilePath = Utils::ChangeExtension(pak->GetAssetPath() + assetPath, ".json");
    rapidjson::Document document;

    if (!JSON_ParseFromFile(metaFilePath.c_str(), "animation metadata", document, false))
        return;

    // Parse manually added entries here.
    rapidjson::Value::ConstMemberIterator dependenciesIt;

    if (!JSON_GetIterator(document, "dependencies", JSONFieldType_e::kArray, dependenciesIt))
        return;

    const rapidjson::Value::ConstArray dependencyArray = dependenciesIt->value.GetArray();

    if (dependencyArray.Empty())
        return;

    int depIndex = -1;
    for (const auto& dependency : dependencyArray)
    {
        depIndex++;

        if (dependency.IsString())
        {
            const size_t nameLen = dependency.GetStringLength();

            if (nameLen < ASEQ_DEPENDENCY_MIN_STR_LEN)
            {
                Warning("Listed animation sequence dependency #%i has a name that is too short! [%zu < %zu]\n",
                    depIndex, nameLen, (size_t)ASEQ_DEPENDENCY_MIN_STR_LEN);
                continue; // Invalid dependency name.
            }

            AnimSeq_ClassifyAndAddDependency(dependency.GetString(), dependencies);
        }
        else
        {
            PakGuid_t guid;

            if (JSON_ParseNumber(dependency, guid))
            {
                if (dependencies[ASEQ_DEP_MODEL].find(guid) != dependencies[ASEQ_DEP_MODEL].end() ||
                    dependencies[ASEQ_DEP_SETTINGS].find(guid) != dependencies[ASEQ_DEP_SETTINGS].end())
                    continue;

                // From a numeric entry, we cannot classify what kind of asset it is.
                // Store it as a generic dependency.
                dependencies[ASEQ_DEP_GENERIC].insert(guid);
            }
        }
    }
}

// v11 guid arrays carry no element count for effects, so the stock list is
// reproduced exactly: order and repeats preserved. Returns false without a list.
static bool AnimSeq_ParseOrderedDependenciesFromMap(CPakFileBuilder* const pak, const char* const assetPath,
    std::vector<PakGuid_t>(&dependencies)[ASEQ_DEP_COUNT])
{
    const std::string metaFilePath = Utils::ChangeExtension(pak->GetAssetPath() + assetPath, ".json");
    rapidjson::Document document;

    if (!JSON_ParseFromFile(metaFilePath.c_str(), "animation metadata", document, false))
        return false;

    rapidjson::Value::ConstMemberIterator dependenciesIt;

    if (!JSON_GetIterator(document, "dependencies", JSONFieldType_e::kArray, dependenciesIt) || dependenciesIt->value.Empty())
        return false;

    int depIndex = -1;
    for (const auto& dependency : dependenciesIt->value.GetArray())
    {
        depIndex++;

        if (dependency.IsString())
        {
            if (dependency.GetStringLength() < ASEQ_DEPENDENCY_MIN_STR_LEN)
            {
                Warning("Listed animation sequence dependency #%i has a name that is too short! [%zu < %zu]\n",
                    depIndex, (size_t)dependency.GetStringLength(), (size_t)ASEQ_DEPENDENCY_MIN_STR_LEN);
                continue;
            }

            const char* const name = dependency.GetString();

            // asqd payloads are referenced by their animdesc, not listed as dependencies.
            if (strncmp(name, "animseq_data/", 13) == 0)
                continue;

            dependencies[AnimSeq_ClassifyDependency(name)].push_back(AnimSeq_GuidFromDependencyName(name));
        }
        else
        {
            PakGuid_t guid;

            if (JSON_ParseNumber(dependency, guid))
                dependencies[ASEQ_DEP_GENERIC].push_back(guid);
        }
    }

    return true;
}

// page chunk structure and order:
// - header HEAD        (align=8)
// - data   CPU         (align=1?8) dependencies, name, then rmdl. unlike models, this is aligned to 1 since we don't have BVH4 collision data here, aligned to 8 if we have dependencies.
static void AnimSeq_InternalAddAnimSeq(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath)
{
    PakAsset_t& asset = pak->BeginAsset(assetGuid, assetPath);
    const std::string rseqFilePath = pak->GetAssetPath() + assetPath;

    // begin rseq input
    BinaryIO rseqInput;

    if (!rseqInput.Open(rseqFilePath, BinaryIO::Mode_e::Read))
    {
        Error("Failed to open animseq asset \"%s\".\n", assetPath);
        return;
    }

    PakPageLump_s hdrLump = pak->CreatePageLump(sizeof(AnimSeqAssetHeader_t), SF_HEAD, 8);
    AnimSeqAssetHeader_t* const hdr = reinterpret_cast<AnimSeqAssetHeader_t*>(hdrLump.data);

    const size_t rseqFileSize = rseqInput.GetSize();
    uint8_t* const tempAseqBuf = static_cast<uint8_t*>(GetGlobalScratch().Allocate(rseqFileSize));

    // write the rseq data into the data buffer
    rseqInput.Read(tempAseqBuf, rseqFileSize);
    rseqInput.Close();

    // Parse out the dependencies which we need to know in advance.
    // NOTE: original paks duplicate the dependencies for animation
    // sequences, but this is not necessary, so we drop duplicates.
    std::set<PakGuid_t> dependencies[ASEQ_DEP_COUNT];

    AnimSeq_ParseDependenciesFromData(tempAseqBuf, dependencies);
    AnimSeq_ParseDependenciesFromMap(pak, assetPath, dependencies);

    // Validate that all referenced assets exist in the pak or build list
    for (size_t i = 0; i < ASEQ_DEP_COUNT; i++)
    {
        for (const PakGuid_t depGuid : dependencies[i])
        {
            // Check if already added to pak
            bool found = pak->GetAssetByGuid(depGuid, nullptr, true) != nullptr;

            // If not found in pak, check if it's in the build list
            if (!found)
                found = pak->IsKnownAssetGuid(depGuid);

            //if (!found)
              //  Error("Animseq asset '%s' references asset (0x%llX) which is not included in the current pak or json.\n", assetPath, depGuid);
        }
    }

    const size_t numDependencies = dependencies[ASEQ_DEP_GENERIC].size() + dependencies[ASEQ_DEP_MODEL].size() + dependencies[ASEQ_DEP_SETTINGS].size();

    const size_t dependenciesBufSize = numDependencies * sizeof(PakGuid_t);
    const size_t rseqNameBufLen = strlen(assetPath) + 1;

    PakPageLump_s dataLump = pak->CreatePageLump((dependenciesBufSize + rseqNameBufLen + rseqFileSize), SF_CPU, numDependencies > 0 ? 8 : 1);
    asset.ExpandGuidBuf(numDependencies);

    size_t bufferBase = 0;

    for (size_t i = 0; i < ASEQ_DEP_COUNT; i++)
    {
        const std::set<PakGuid_t>& set = dependencies[i];

        if (set.empty())
            continue;

        if (i == ASEQ_DEP_MODEL)
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_t, pModels), dataLump, bufferBase);
            hdr->modelCount = (uint32_t)set.size();
        }
        else if (i == ASEQ_DEP_SETTINGS)
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_t, pSettings), dataLump, bufferBase);
            hdr->settingsCount = (uint32_t)set.size();
        }

        for (size_t j = 0; j < set.size(); j++)
        {
            std::set<PakGuid_t>::iterator it = set.begin();
            std::advance(it, j);

            const PakGuid_t guidToCopy = *it;
            reinterpret_cast<PakGuid_t*>(&dataLump.data[bufferBase])[j] = guidToCopy;

            Pak_RegisterGuidRefAtOffset(guidToCopy, bufferBase + (j * sizeof(PakGuid_t)), dataLump, asset);
        }

        bufferBase += set.size() * sizeof(PakGuid_t);
    }

    const size_t nameOffset = dependenciesBufSize;
    const size_t dataOffset = dependenciesBufSize + rseqNameBufLen;

    // write the rseq file path into the data buffer
    memcpy(dataLump.data + nameOffset, assetPath, rseqNameBufLen);
    memcpy(dataLump.data + dataOffset, tempAseqBuf, rseqFileSize);

    // tempAseqBuf uses scratch allocator, no need to free
    // It will be reused for the next asset

    const mstudioseqdesc_t& seqdesc = *reinterpret_cast<mstudioseqdesc_t*>(dataLump.data + dataOffset);

    pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_t, szname), dataLump, nameOffset);
    pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_t, data), dataLump, dataOffset);

    if (seqdesc.numautolayers > 0)
        asset.ExpandGuidBuf(seqdesc.numautolayers);

    rmem dataBuf(dataLump.data);
    dataBuf.seek(dataOffset + seqdesc.autolayerindex, rseekdir::beg);

    // Iterate over each of the sequence's autolayers to register each of the autolayer GUIDs
    // This is required as otherwise the game will crash while trying to dereference a non-converted GUID.
    for (int i = 0; i < seqdesc.numautolayers; ++i)
    {
        dataBuf.seek(dataOffset + seqdesc.autolayerindex + (i * sizeof(mstudioautolayer_t)), rseekdir::beg);
        const mstudioautolayer_t* const autolayer = dataBuf.get<const mstudioautolayer_t>();

        const size_t offset = dataBuf.getPosition() + offsetof(mstudioautolayer_t, guid);
        Pak_RegisterGuidRefAtOffset(autolayer->guid, offset, dataLump, asset);
    }

    asset.InitAsset(hdrLump.GetPointer(), sizeof(AnimSeqAssetHeader_t), PagePtr_t::NullPtr(), ASEQ_VERSION, AssetType::ASEQ);
    asset.SetHeaderPointer(hdrLump.data);

    pak->FinishAsset();
}

// v11 .rseq blobs use the v16 "compressed" seqdesc (uint16 packed offsets), NOT the
// v7 mstudioseqdesc_t. Walk events through that layout to discover embedded '@'
// dependencies. Reading this with the v7 struct lands numevents/eventindex on the
// wrong fields and walks garbage -> AV, so this MUST stay v16-specific.
static void AnimSeq_ParseDependenciesFromData_v16(const uint8_t* const data, std::set<PakGuid_t>(&dependencies)[ASEQ_DEP_COUNT])
{
    const mstudioseqdesc_v16_t& seqdesc = *reinterpret_cast<const mstudioseqdesc_v16_t*>(data);

    for (int i = 0; i < seqdesc.numevents; i++)
    {
        const mstudioevent_v16_t* const event = seqdesc.pEvent(i);
        const char* const options = seqdesc.pEventOptions(event);

        const char* const depStart = strchr(options, '@');

        if (!depStart || *(depStart + 1) == '\0')
            continue; // '@' not found or nothing after '@'.

        const char* start = strchr(depStart + 1, ' ');

        if (!start || *(start + 1) == '\0')
            continue; // Start of asset name not found or empty.

        start++; // advance over the ' ' to the asset name.

        const char* end = strchr(start, ' ');
        if (!end)
            end = options + strlen(options);

        const size_t nameLen = (end - start);

        if (nameLen < ASEQ_DEPENDENCY_MIN_STR_LEN)
        {
            Warning("Embedded animation sequence dependency #%i has a name that is too short! [%zu < %zu]\n",
                i, nameLen, (size_t)ASEQ_DEPENDENCY_MIN_STR_LEN);
            continue;
        }

        char stack[256];
        memcpy(stack, start, nameLen);
        stack[nameLen] = '\0';
        AnimSeq_ClassifyAndAddDependency(stack, dependencies);
    }
}

// S21-native v11 (64-byte AnimSeqAssetHeader_v11_t). Same .rseq input as v7, but the
// blob is a v16 seqdesc (dep + autolayer parsing go through mstudioseqdesc_v16_t), and
// the header grew (dep pointers at +0x20/0x28/0x30, u16 counts, an effectAssets pointer
// + runtime fields). Verified byte-exact against the shipping district paks for the dep-less seqs.
static void AnimSeq_InternalAddAnimSeq_v11(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath)
{
    PakAsset_t& asset = pak->BeginAsset(assetGuid, assetPath);
    const std::string rseqFilePath = pak->GetAssetPath() + assetPath;

    BinaryIO rseqInput;
    if (!rseqInput.Open(rseqFilePath, BinaryIO::Mode_e::Read))
    {
        Error("Failed to open animseq asset \"%s\".\n", assetPath);
        return;
    }

    PakPageLump_s hdrLump = pak->CreatePageLump(sizeof(AnimSeqAssetHeader_v11_t), SF_HEAD, 8);
    AnimSeqAssetHeader_v11_t* const hdr = reinterpret_cast<AnimSeqAssetHeader_v11_t*>(hdrLump.data);

    const size_t rseqFileSize = rseqInput.GetSize();
    if (rseqFileSize < sizeof(mstudioseqdesc_v16_t))
        Error("Animseq \"%s\" is %zu bytes; too small for a sequence descriptor.\n", assetPath, rseqFileSize);

    uint8_t* const tempAseqBuf = static_cast<uint8_t*>(GetGlobalScratch().Allocate(rseqFileSize));
    rseqInput.Read(tempAseqBuf, rseqFileSize);
    rseqInput.Close();

    std::vector<PakGuid_t> dependencies[ASEQ_DEP_COUNT];

    if (!AnimSeq_ParseOrderedDependenciesFromMap(pak, assetPath, dependencies))
    {
        std::set<PakGuid_t> scanned[ASEQ_DEP_COUNT];
        AnimSeq_ParseDependenciesFromData_v16(tempAseqBuf, scanned);

        for (size_t i = 0; i < ASEQ_DEP_COUNT; i++)
            dependencies[i].assign(scanned[i].begin(), scanned[i].end());
    }

    const size_t numDependencies = dependencies[ASEQ_DEP_GENERIC].size() + dependencies[ASEQ_DEP_MODEL].size() + dependencies[ASEQ_DEP_SETTINGS].size();
    const size_t dependenciesBufSize = numDependencies * sizeof(PakGuid_t);
    const size_t rseqNameBufLen = strlen(assetPath) + 1;

    PakPageLump_s dataLump = pak->CreatePageLump((dependenciesBufSize + rseqNameBufLen + rseqFileSize), SF_CPU, numDependencies > 0 ? 8 : 1);
    asset.ExpandGuidBuf(numDependencies);

    // Stock layout: prop models, then effects, then anim window settings.
    constexpr AseqDependencyType_e writeOrder[ASEQ_DEP_COUNT] = { ASEQ_DEP_MODEL, ASEQ_DEP_GENERIC, ASEQ_DEP_SETTINGS };

    size_t bufferBase = 0;
    for (const AseqDependencyType_e i : writeOrder)
    {
        const std::vector<PakGuid_t>& set = dependencies[i];
        if (set.empty())
            continue;

        if (i == ASEQ_DEP_MODEL)
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, pModels), dataLump, bufferBase);
            hdr->numModels = (uint16_t)set.size();
        }
        else if (i == ASEQ_DEP_SETTINGS)
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, pSettings), dataLump, bufferBase);
            hdr->numAnimWindows = (uint16_t)set.size();
        }
        else // ASEQ_DEP_GENERIC -> effectAssets in v11 (efct/aseq); no count field.
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, pEffects), dataLump, bufferBase);
        }

        for (size_t j = 0; j < set.size(); j++)
        {
            const PakGuid_t guidToCopy = set[j];
            reinterpret_cast<PakGuid_t*>(&dataLump.data[bufferBase])[j] = guidToCopy;
            Pak_RegisterGuidRefAtOffset(guidToCopy, bufferBase + (j * sizeof(PakGuid_t)), dataLump, asset);
        }

        bufferBase += set.size() * sizeof(PakGuid_t);
    }

    const size_t nameOffset = dependenciesBufSize;
    const size_t dataOffset = dependenciesBufSize + rseqNameBufLen;

    memcpy(dataLump.data + nameOffset, assetPath, rseqNameBufLen);
    memcpy(dataLump.data + dataOffset, tempAseqBuf, rseqFileSize);

    const mstudioseqdesc_v16_t& seqdesc = *reinterpret_cast<mstudioseqdesc_v16_t*>(dataLump.data + dataOffset);

    pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, szname), dataLump, nameOffset);
    pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, data), dataLump, dataOffset);

    if (seqdesc.numautolayers > 0)
        asset.ExpandGuidBuf(seqdesc.numautolayers);

    const int autolayerBase = Studio_FixOffset_v16(seqdesc.autolayerindex);
    for (int i = 0; i < seqdesc.numautolayers; ++i)
    {
        const size_t autolayerOff = dataOffset + autolayerBase + (i * sizeof(mstudioautolayer_v8_t));
        const mstudioautolayer_v8_t* const autolayer = reinterpret_cast<const mstudioautolayer_v8_t*>(dataLump.data + autolayerOff);

        const size_t offset = autolayerOff + offsetof(mstudioautolayer_v8_t, sequence);
        Pak_RegisterGuidRefAtOffset(autolayer->sequence, offset, dataLump, asset);
    }

    asset.InitAsset(hdrLump.GetPointer(), sizeof(AnimSeqAssetHeader_v11_t), PagePtr_t::NullPtr(), ASEQ_VERSION_V11, AssetType::ASEQ);
    asset.SetHeaderPointer(hdrLump.data);

    pak->FinishAsset();
}

void Assets::AddAnimSeqAsset_v11(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    UNUSED(mapEntry);
    AnimSeq_InternalAddAnimSeq_v11(pak, assetGuid, assetPath);
}

// S30-native aseq v14: v11 header field offsets, v13 .rseq blob (116 B seqdesc, u16 blend offsets, 48 B animdescs).
// An animdesc's animDataAsset (+0x18) names its asqd asset. A sibling "<name>_extn" is the streamable slot (+0x38, size +0x1C).
static constexpr size_t SEQDESC_V13_SIZE = 116;
static constexpr size_t SEQDESC_V13_NUMBLENDS = 40;
static constexpr size_t SEQDESC_V13_ANIMINDEXINDEX = 42;
static constexpr size_t SEQDESC_V13_NUMAUTOLAYERS = 78;
static constexpr size_t SEQDESC_V13_AUTOLAYERINDEX = 80;
static constexpr size_t AUTOLAYER_V8_SIZE = 32;
static constexpr size_t ANIMDESC_V13_SIZE = 48;
static constexpr size_t ANIMDESC_V13_ANIMDATA = 24;

static bool AnimSeq_ReadFile(const std::string& path, std::vector<uint8_t>& out)
{
    BinaryIO input;
    if (!input.Open(path, BinaryIO::Mode_e::Read))
        return false;

    out.resize(input.GetSize());
    input.Read(out.data(), out.size());
    input.Close();
    return true;
}

// Returns the asqd guid of each blend, in blend order, and the offset of each animdesc.
static std::vector<PakGuid_t> AnimSeq_ReadV13AnimData(const std::vector<uint8_t>& rseq, const char* const assetPath, std::vector<size_t>& animDescOffsets)
{
    if (rseq.size() < SEQDESC_V13_SIZE)
        Error("Animseq \"%s\" is %zu bytes; too small for a v13 sequence descriptor.\n", assetPath, rseq.size());

    uint16_t numBlends = 0;
    uint16_t animIndexIndex = 0;
    memcpy(&numBlends, &rseq[SEQDESC_V13_NUMBLENDS], sizeof(numBlends));
    memcpy(&animIndexIndex, &rseq[SEQDESC_V13_ANIMINDEXINDEX], sizeof(animIndexIndex));

    if (static_cast<size_t>(animIndexIndex) + 2 * static_cast<size_t>(numBlends) > rseq.size())
        Error("Animseq \"%s\" has a blend table past its end.\n", assetPath);

    std::vector<PakGuid_t> animDataGuids;

    for (uint16_t i = 0; i < numBlends; ++i)
    {
        uint16_t animDescOffset = 0;
        memcpy(&animDescOffset, &rseq[animIndexIndex + 2 * static_cast<size_t>(i)], sizeof(animDescOffset));

        if (static_cast<size_t>(animDescOffset) + ANIMDESC_V13_SIZE > rseq.size())
            Error("Animseq \"%s\" blend %u points past its end.\n", assetPath, static_cast<unsigned>(i));

        PakGuid_t animDataGuid = 0;
        memcpy(&animDataGuid, &rseq[animDescOffset + ANIMDESC_V13_ANIMDATA], sizeof(animDataGuid));

        animDescOffsets.push_back(animDescOffset);
        animDataGuids.push_back(animDataGuid);
    }

    return animDataGuids;
}

// Autolayers are mstudioautolayer_v8_t records; the sequence guid leads each 32-byte record.
static void AnimSeq_ReadV13AutoLayers(const std::vector<uint8_t>& rseq, const char* const assetPath, std::vector<size_t>& autoLayerOffsets, std::vector<PakGuid_t>& autoLayerGuids)
{
    uint16_t numAutoLayers = 0;
    uint16_t autoLayerIndex = 0;
    memcpy(&numAutoLayers, &rseq[SEQDESC_V13_NUMAUTOLAYERS], sizeof(numAutoLayers));
    memcpy(&autoLayerIndex, &rseq[SEQDESC_V13_AUTOLAYERINDEX], sizeof(autoLayerIndex));

    if (static_cast<size_t>(autoLayerIndex) + AUTOLAYER_V8_SIZE * static_cast<size_t>(numAutoLayers) > rseq.size())
        Error("Animseq \"%s\" has an autolayer table past its end.\n", assetPath);

    for (uint16_t i = 0; i < numAutoLayers; ++i)
    {
        const size_t offset = autoLayerIndex + AUTOLAYER_V8_SIZE * static_cast<size_t>(i);
        PakGuid_t guid = 0;
        memcpy(&guid, &rseq[offset], sizeof(guid));

        autoLayerOffsets.push_back(offset);
        autoLayerGuids.push_back(guid);
    }
}

static void AnimSeq_InternalAddAnimSeqData(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath)
{
    std::vector<uint8_t> blob;
    if (!AnimSeq_ReadFile(pak->GetAssetPath() + assetPath, blob) || blob.empty())
        Error("Failed to read animseq data \"%s\".\n", assetPath);

    PakAsset_t& asset = pak->BeginAsset(assetGuid, assetPath);

    PakPageLump_s hdrLump = pak->CreatePageLump(8, SF_HEAD, 8);
    PakPageLump_s dataLump = pak->CreatePageLump(blob.size(), SF_CPU, 8);
    memcpy(dataLump.data, blob.data(), blob.size());

    pak->AddPointer(hdrLump, 0, dataLump, 0);

    asset.InitAsset(hdrLump.GetPointer(), 8, PagePtr_t::NullPtr(), ASQD_VERSION_V1, AssetType::ASQD);
    asset.SetHeaderPointer(hdrLump.data);

    pak->FinishAsset();
}

static void AnimSeq_AutoAddAnimData(CPakFileBuilder* const pak, const PakGuid_t guid)
{
    if (pak->GetAssetByGuid(guid, nullptr, true))
        return;

    char assetPath[64];
    snprintf(assetPath, sizeof(assetPath), "animseq_data/0x%016llX.asqd", static_cast<unsigned long long>(guid));

    if (!fs::exists(pak->GetAssetPath() + assetPath))
        Error("Animseq data 0x%016llX is missing from the build (expected \"%s\").\n", static_cast<unsigned long long>(guid), assetPath);

    Debug("Auto-adding 'asqd' asset \"%s\".\n", assetPath);
    AnimSeq_InternalAddAnimSeqData(pak, guid, assetPath);
}

static void AnimSeq_InternalAddAnimSeq_v14(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath)
{
    const std::string rseqFilePath = pak->GetAssetPath() + assetPath;
    std::vector<uint8_t> rseq;
    if (!AnimSeq_ReadFile(rseqFilePath, rseq))
        Error("Failed to open animseq asset \"%s\".\n", assetPath);

    std::vector<size_t> animDescOffsets;
    const std::vector<PakGuid_t> animDataGuids = AnimSeq_ReadV13AnimData(rseq, assetPath, animDescOffsets);

    std::vector<size_t> autoLayerOffsets;
    std::vector<PakGuid_t> autoLayerGuids;
    AnimSeq_ReadV13AutoLayers(rseq, assetPath, autoLayerOffsets, autoLayerGuids);

    for (const PakGuid_t animDataGuid : animDataGuids)
    {
        if (animDataGuid)
            AnimSeq_AutoAddAnimData(pak, animDataGuid);
    }

    std::vector<uint8_t> extn;
    const std::string extnFilePath = rseqFilePath + "_extn";
    if (fs::exists(extnFilePath) && !AnimSeq_ReadFile(extnFilePath, extn))
        Error("Failed to read animseq extension for \"%s\".\n", assetPath);

    std::vector<PakGuid_t> dependencies[ASEQ_DEP_COUNT];
    AnimSeq_ParseOrderedDependenciesFromMap(pak, assetPath, dependencies);

    // An autolayer's sequence is carried by its autolayer record, not by the effect list.
    std::vector<PakGuid_t>& generic = dependencies[ASEQ_DEP_GENERIC];
    generic.erase(std::remove_if(generic.begin(), generic.end(), [&](const PakGuid_t guid) {
        return std::find(autoLayerGuids.begin(), autoLayerGuids.end(), guid) != autoLayerGuids.end();
    }), generic.end());

    const size_t numDependencies = dependencies[ASEQ_DEP_GENERIC].size() + dependencies[ASEQ_DEP_MODEL].size() + dependencies[ASEQ_DEP_SETTINGS].size();
    const size_t dependenciesBufSize = numDependencies * sizeof(PakGuid_t);
    const size_t rseqNameBufLen = strlen(assetPath) + 1;

    const size_t nameOffset = dependenciesBufSize;
    const size_t dataOffset = nameOffset + rseqNameBufLen;
    const size_t extnOffset = IALIGN8(dataOffset + rseq.size());
    const size_t dataBufSize = extn.empty() ? dataOffset + rseq.size() : extnOffset + extn.size();

    PakAsset_t& asset = pak->BeginAsset(assetGuid, assetPath);

    PakPageLump_s hdrLump = pak->CreatePageLump(sizeof(AnimSeqAssetHeader_v11_t), SF_HEAD, 8);
    AnimSeqAssetHeader_v11_t* const hdr = reinterpret_cast<AnimSeqAssetHeader_v11_t*>(hdrLump.data);

    PakPageLump_s dataLump = pak->CreatePageLump(dataBufSize, SF_CPU, 8);
    asset.ExpandGuidBuf(numDependencies + animDataGuids.size() + autoLayerGuids.size());

    // Stock layout: prop models, then effects, then anim window settings.
    constexpr AseqDependencyType_e writeOrder[ASEQ_DEP_COUNT] = { ASEQ_DEP_MODEL, ASEQ_DEP_GENERIC, ASEQ_DEP_SETTINGS };

    size_t bufferBase = 0;
    for (const AseqDependencyType_e i : writeOrder)
    {
        const std::vector<PakGuid_t>& set = dependencies[i];
        if (set.empty())
            continue;

        if (i == ASEQ_DEP_MODEL)
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, pModels), dataLump, bufferBase);
            hdr->numModels = (uint16_t)set.size();
        }
        else if (i == ASEQ_DEP_SETTINGS)
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, pSettings), dataLump, bufferBase);
            hdr->numAnimWindows = (uint16_t)set.size();
        }
        else
        {
            pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, pEffects), dataLump, bufferBase);
        }

        for (size_t j = 0; j < set.size(); j++)
        {
            reinterpret_cast<PakGuid_t*>(&dataLump.data[bufferBase])[j] = set[j];
            Pak_RegisterGuidRefAtOffset(set[j], bufferBase + (j * sizeof(PakGuid_t)), dataLump, asset);
        }

        bufferBase += set.size() * sizeof(PakGuid_t);
    }

    memcpy(dataLump.data + nameOffset, assetPath, rseqNameBufLen);
    memcpy(dataLump.data + dataOffset, rseq.data(), rseq.size());

    // Blends may share an animdesc; a slot listed twice is fixed up twice, and the second pass
    // reads a pointer as a guid (S30 "Pak file consistency error").
    std::vector<size_t> registeredDescs;
    for (size_t i = 0; i < animDataGuids.size(); ++i)
    {
        if (!animDataGuids[i] || std::find(registeredDescs.begin(), registeredDescs.end(), animDescOffsets[i]) != registeredDescs.end())
            continue;
        registeredDescs.push_back(animDescOffsets[i]);
        Pak_RegisterGuidRefAtOffset(animDataGuids[i], dataOffset + animDescOffsets[i] + ANIMDESC_V13_ANIMDATA, dataLump, asset);
    }

    for (size_t i = 0; i < autoLayerGuids.size(); ++i)
    {
        if (autoLayerGuids[i])
            Pak_RegisterGuidRefAtOffset(autoLayerGuids[i], dataOffset + autoLayerOffsets[i], dataLump, asset);
    }

    pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, szname), dataLump, nameOffset);
    pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, data), dataLump, dataOffset);

    if (!extn.empty())
    {
        memcpy(dataLump.data + extnOffset, extn.data(), extn.size());
        hdr->streamableDataSize = static_cast<uint32_t>(extn.size());
        pak->AddPointer(hdrLump, offsetof(AnimSeqAssetHeader_v11_t, streamableDataTempMem), dataLump, extnOffset);
    }

    asset.InitAsset(hdrLump.GetPointer(), sizeof(AnimSeqAssetHeader_v11_t), PagePtr_t::NullPtr(), ASEQ_VERSION_V14, AssetType::ASEQ);
    asset.SetHeaderPointer(hdrLump.data);

    pak->FinishAsset();
}

void Assets::AddAnimSeqAsset_v14(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    UNUSED(mapEntry);
    AnimSeq_InternalAddAnimSeq_v14(pak, assetGuid, assetPath);
}

// The asqd file name carries the guid, so a manifest guid must agree with it.
void Assets::AddAnimSeqDataAsset_v1(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    UNUSED(mapEntry);

    char expectedName[32];
    snprintf(expectedName, sizeof(expectedName), "0x%016llX.asqd", static_cast<unsigned long long>(assetGuid));
    const char* const fileName = strrchr(assetPath, '/');

    if (!fileName || strcmp(fileName + 1, expectedName) != 0)
        Error("Animseq data \"%s\" must be named \"%s\"; set \"$guid\" to match.\n", assetPath, expectedName);

    AnimSeq_InternalAddAnimSeqData(pak, assetGuid, assetPath);
}

PakGuid_t* AnimSeq_AutoAddSequenceRefs(CPakFileBuilder* const pak, uint32_t* const sequenceCount, const rapidjson::Value& mapEntry)
{
    rapidjson::Value::ConstMemberIterator sequencesIt;

    if (!JSON_GetIterator(mapEntry, "$sequences", JSONFieldType_e::kArray, sequencesIt))
        return nullptr;

    const rapidjson::Value::ConstArray sequencesArray = sequencesIt->value.GetArray();

    if (sequencesArray.Empty())
        return nullptr;

    const size_t numSequences = sequencesArray.Size();
    PakGuid_t* const guidBuf = new PakGuid_t[numSequences];

    int64_t seqIndex = -1;
    for (const auto& sequence : sequencesArray)
    {
        seqIndex++;

        char buffer[32]; const char* base = "sequence #";
        char* current = std::copy(base, base + 10, buffer);
        std::to_chars_result result = std::to_chars(current, buffer + sizeof(buffer), seqIndex);

        *result.ptr = '\0';

        const char* sequenceName = nullptr;
        const PakGuid_t guid = Pak_ParseGuidFromObject(sequence, buffer, sequenceName);

        if (sequenceName)
        {
            const PakAsset_t* const existingAsset = pak->GetAssetByGuid(guid, nullptr, true);

            if (!existingAsset)
            {
                Debug("Auto-adding 'aseq' asset \"%s\".\n", sequenceName);

                // Match the build target: S3 dedicated-server paks use aseq v7,
                // S21-native paks use v11. The standalone aseq handler routes via
                // PF_DEDI too, so both entry points stay consistent.
                if (pak->IsFlagSet(PF_DEDI))
                    AnimSeq_InternalAddAnimSeq(pak, guid, sequenceName);
                else if (pak->IsFlagSet(PF_S30))
                    AnimSeq_InternalAddAnimSeq_v14(pak, guid, sequenceName);
                else
                    AnimSeq_InternalAddAnimSeq_v11(pak, guid, sequenceName);
            }
        }

        guidBuf[seqIndex] = guid;
    }

    (*sequenceCount) = static_cast<uint32_t>(numSequences);
    return guidBuf;
}

void Assets::AddAnimSeqAsset_v7(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    UNUSED(mapEntry);
    AnimSeq_InternalAddAnimSeq(pak, assetGuid, assetPath);
}