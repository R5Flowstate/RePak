#include "pch.h"
#include "assets.h"
#include "public/material.h"
#include "public/shaderset.h"
#include "utils/dxutils.h"
#include "logic/rtech.h"

#undef GetObject

extern bool Texture_AutoAddTexture(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const bool forceDisableStreaming);

// returns true if a texture was added to the pak, false if we just use a guid ref
static bool Material_CheckAndAddTexture(CPakFileBuilder* const pak, const rapidjson::Value& texture, const int index, const bool disableStreaming)
{
    // check if texture string is an asset guid (e.g., "0x5DCAT")
    // if it is then we don't add it here as its a reference.
    PakGuid_t textureGuid;
    if (JSON_ParseNumber(texture, textureGuid))
        return false;

    if (texture.GetStringLength() == 0)
        Error("Texture defined in slot #%i was empty.\n", index);

    const char* const texturePath = texture.GetString();
    return Texture_AutoAddTexture(pak, RTech::StringToGuid(texturePath), texturePath, disableStreaming);
}

static short Material_CreateTextures(CPakFileBuilder* const pak, const rapidjson::Value& textures, const bool disableStreaming)
{
    short numTexturesAdded = 0;
    int i = 0;

    for (const auto& texture : textures.GetObject())
    {
        if (Material_CheckAndAddTexture(pak, texture.value, i++, disableStreaming))
            numTexturesAdded++;
    }

    return numTexturesAdded;
}

static size_t Material_GetHighestTextureBindPoint(const rapidjson::Value& textures)
{
    size_t max = 0;

    for (const auto& it : textures.GetObject())
    {
        char* end;
        const size_t index = strtoull(it.name.GetString(), &end, 0);

        if (index > max)
            max = index;
    }

    return max;
}

static size_t Material_AddTextures(CPakFileBuilder* const pak, const rapidjson::Value& mapEntry, const rapidjson::Value& textures)
{
    const bool disableStreaming = JSON_GetValueOrDefault(mapEntry, "disableStreaming", false);
    Material_CreateTextures(pak, textures, disableStreaming);

    // textureSlotCount determines the total number of texture slots in the assigned shaderset.
    // shaderset has a texture input count variable that is used when looping over the texture array
    // and since we can't modify that from here, we have to rely on the user to set this properly!
    const size_t textureCount = JSON_GetValueOrDefault(mapEntry, "textureSlotCount", 0ull);

    return max(textureCount, Material_GetHighestTextureBindPoint(textures) + 1);
}

// there are 2 texture guid blocks, one for permanent and one for streaming.
// we only set the permanent guid refs here, the streaming block is reserved
// for the runtime, which gets initialized at Pak_UpdateMaterialAsset.
static void Material_AddTextureRefs(CPakFileBuilder* const pak, PakPageLump_s& dataChunk, char* const dataBuf, PakAsset_t& asset,
                                     const rapidjson::Value& textures, const size_t alignedPathSize)
{
    size_t curIndex = 0;

    for (auto it = textures.MemberBegin(); it != textures.MemberEnd(); it++, curIndex++)
    {
        const char* const start = it->name.GetString();
        char* end;
        const size_t bindPoint = strtoull(start, &end, 0);

        const rapidjson::Value& val = it->value;
        const size_t strlen = it->name.GetStringLength();

        if (end != &start[strlen])
            Error("Unable to determine bind point for texture #%zu.\n", curIndex);

        bool success;
        const PakGuid_t textureGuid = Pak_ParseGuid(val, &success);

        if (!success)
            Error("Unable to parse texture #%zu (bind point #%zu).\n", curIndex, bindPoint);

        reinterpret_cast<PakGuid_t*>(dataBuf)[bindPoint] = textureGuid;
        const size_t offset = alignedPathSize + (bindPoint * sizeof(PakGuid_t));

        Pak_RegisterGuidRefAtOffset(textureGuid, offset, dataChunk, asset);

        //if (!pak->GetAssetByGuid(textureGuid))
        //    Warning("Texture #%zu (bind point #%zu) not found on disk; treating as external reference.\n", curIndex, bindPoint);
    }
}

static bool Material_ParseDXStateFlags(const rapidjson::Value& mapEntry, int& blendStateMask, int& depthStencilFlags, int& rasterizerFlags)
{
    JSON_ParseNumberRequired(mapEntry, "blendStateMask", blendStateMask);
    JSON_ParseNumberRequired(mapEntry, "depthStencilFlags", depthStencilFlags);
    JSON_ParseNumberRequired(mapEntry, "rasterizerFlags", rasterizerFlags);

    return true;
}

template <size_t BLEND_STATE_COUNT>
static void Material_ParseBlendStateFlags(const rapidjson::Value& mapEntry, unsigned int blendStates[BLEND_STATE_COUNT])
{
    rapidjson::Document::ConstMemberIterator blendStatesIt;
    JSON_GetRequired(mapEntry, "blendStates", blendStatesIt);

    const rapidjson::Value& blendStateJson = blendStatesIt->value;

    if (!blendStateJson.IsArray())
    {
        Error("Unsupported type for blend state flags (expected %s, got %s).\n",
            JSON_InternalTypeToString(blendStateJson.GetType()), JSON_InternalTypeToString(rapidjson::kArrayType));
    }

    const rapidjson::Value::ConstArray blendStateElems = blendStateJson.GetArray();
    const size_t numBlendStates = blendStateElems.Size();

    if (numBlendStates != BLEND_STATE_COUNT)
    {
        Error("Expected %zu blend state flags, found %zu.\n", BLEND_STATE_COUNT, numBlendStates);
    }

    for (size_t i = 0; i < numBlendStates; i++)
    {
        const rapidjson::Value& obj = blendStateElems[i];
        uint32_t blendState;

        if (!JSON_ParseNumber(obj, blendState))
            Error("Failed parsing blend state flag #%zu.\n", i);

        blendStates[i] = blendState;
    }
}

template <typename MaterialDXState_t>
static void Material_SetDXStates(const rapidjson::Value& mapEntry, MaterialDXState_t dxStates[MAT_DX_STATE_COUNT])
{
    int blendStateMask, depthStencilFlags, rasterizerFlags;
    Material_ParseDXStateFlags(mapEntry, blendStateMask, depthStencilFlags, rasterizerFlags);

    static const int totalBlendStateCount = ARRAYSIZE(dxStates[0].blendStates);

    unsigned int blendStateMap[totalBlendStateCount];
    Material_ParseBlendStateFlags<totalBlendStateCount>(mapEntry, blendStateMap);

    for (int i = 0; i < MAT_DX_STATE_COUNT; i++)
    {
        MaterialDXState_t& dxState = dxStates[i];

        dxState.blendStateMask = blendStateMask;
        dxState.depthStencilFlags = (uint16_t)depthStencilFlags;
        dxState.rasterizerFlags = (uint16_t)rasterizerFlags;

        for (int j = 0; j < ARRAYSIZE(dxState.blendStates); j++)
        {
            MaterialBlendState_t& blendState = dxState.blendStates[j];
            blendState = MaterialBlendState_t(blendStateMap[j]);
        }
    }
}

static bool Material_GetPassMaterialKeyForType(const rapidjson::Value& mapEntry, const RenderPassMaterial_e type, rapidjson::Value::ConstMemberIterator& it)
{
    switch (type)
    {
    case DEPTH_SHADOW:       return JSON_GetIterator(mapEntry, "$depthShadowMaterial", it);
    case DEPTH_PREPASS:      return JSON_GetIterator(mapEntry, "$depthPrepassMaterial", it);
    case DEPTH_VSM:          return JSON_GetIterator(mapEntry, "$depthVSMMaterial", it);
    case DEPTH_SHADOW_TIGHT: return JSON_GetIterator(mapEntry, "$depthShadowTightMaterial", it);
    case COL_PASS:           return JSON_GetIterator(mapEntry, "$colpassMaterial", it);
    default: assert(0); return false;
    }
}

static PakGuid_t Material_DetermineDefaultDepthMaterial(const RenderPassMaterial_e depthType, const MaterialShaderType_e shaderType, const int rasterizerFlags)
{
    switch (depthType)
    {
    case DEPTH_SHADOW:
        return RTech::StringToGuid(Utils::VFormat("material/code_private/depth_shadow%s_%s.rpak", 
            ((rasterizerFlags & 0x4) && !(rasterizerFlags & 0x2)) ? "_frontculled" : "", s_materialShaderTypeNames[shaderType]).c_str());
    case DEPTH_PREPASS:
        return RTech::StringToGuid(Utils::VFormat("material/code_private/depth_prepass%s_%s.rpak", 
            ((rasterizerFlags & 0x2) && !(rasterizerFlags & 0x4)) ? "_twosided" : "", s_materialShaderTypeNames[shaderType]).c_str());
    case DEPTH_VSM:
        return RTech::StringToGuid(Utils::VFormat("material/code_private/depth_vsm_%s.rpak", s_materialShaderTypeNames[shaderType]).c_str());
    case DEPTH_SHADOW_TIGHT:
        return RTech::StringToGuid(Utils::VFormat("material/code_private/depth_shadow_tight_%s.rpak", s_materialShaderTypeNames[shaderType]).c_str());
    case COL_PASS:
        return 0; // the default for colpass is 0.
    default:
        // code bug
        assert(0);
        return 0;
    }
}

bool Material_AutoAddMaterial(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const int assetVersion);

void MaterialAsset_t::SetupDepthMaterials(CPakFileBuilder* const pak, const rapidjson::Value& mapEntry)
{
    if (this->materialTypeStr == "wld")
        Warning("WLD materials do not have generic depth materials, make sure that you have set them to 0 or have created your own.\n");

    // titanfall 2 (v12) doesn't have depth_tight, so it has 1 less depth material.
    const int depthMatCount = this->assetVersion >= 15 ? RENDER_PASS_MAT_COUNT : (RENDER_PASS_MAT_COUNT - 1);

    for (int i = 0; i < depthMatCount; i++)
    {
        // Titanfall 2 doesn't have depth tight, which is the last depth material,
        // for Apex Legends. Set the IDX to COL_PASS if we are on the last depth
        // material for Titanfall 2, this is to skip the depth tight index that is
        // used in code. We might want to split this logic up for Titanfall 2 in
        // the future to avoid confusion and bugs or regressions.
        const int actualIdx = i == (depthMatCount - 1) ? COL_PASS : i;

        const RenderPassMaterial_e depthMatType = (RenderPassMaterial_e)actualIdx;
        PakGuid_t& passMaterial = passMaterials[actualIdx];

        rapidjson::Value::ConstMemberIterator it;
        if (!Material_GetPassMaterialKeyForType(mapEntry, depthMatType, it))
        {
            // Use code_private depth materials if user didn't explicitly defined or nulled the field.
            passMaterial = Material_DetermineDefaultDepthMaterial(depthMatType, materialType, dxStates[0].rasterizerFlags);
            continue;
        }

        const char* materialPath = nullptr;
        passMaterial = Pak_ParseGuidFromObject(it->value, s_renderPassMaterialNames[actualIdx], materialPath);

        if (!materialPath)
            continue;

        Material_AutoAddMaterial(pak, passMaterial, materialPath, this->assetVersion);
    }
}

static inline void CheckCountOrError(const rapidjson::Value::ConstArray& elements, const size_t expectedCount, const char* const fieldName)
{
    const size_t elemCount = elements.Size();

    if (elemCount != expectedCount)
        Error("Expected %zu elements for field \"%s\", found %zu.\n", expectedCount, fieldName, elemCount);
}

/*
* note(amos): commented for now until we can parse shaders and set all fields
*             correctly. currently, when we fall back to this when a cpu asset
*             hasn't been found the material will always end up looking incorrect.
static inline void Material_SetTintOverrides(const rapidjson::Value& mapEntry, const char* const fieldName, float tintVars[3])
{
    rapidjson::Value::ConstMemberIterator it;

    if (JSON_GetIterator(mapEntry, fieldName, JSONFieldType_e::kArray, it))
    {
        const rapidjson::Value::ConstArray elements = it->value.GetArray();
        CheckCountOrError(elements, 3, fieldName);

        for (int i = 0; i < 3; i++)
            tintVars[i] = elements[i].GetFloat();
    }
}

static inline void Material_SetUVOverrides(const rapidjson::Value& mapEntry, const char* const fieldName, uvTransform_t& transform)
{
    rapidjson::Value::ConstMemberIterator it;

    if (JSON_GetIterator(mapEntry, fieldName, JSONFieldType_e::kArray, it))
    {
        const rapidjson::Value::ConstArray elements = it->value.GetArray();
        CheckCountOrError(elements, 6, fieldName);

        for (int i = 0; i < 6; i++)
            *transform.pFloat(i) = elements[i].GetFloat();
    }
}

// shader parsing eventually
static void Material_SetupDXBufferFromJson(GenericShaderBuffer* shaderBuf, const rapidjson::Value& mapEntry)
{
    float layerBlendRamp;

    if (JSON_GetValue(mapEntry, "layerBlendRamp", layerBlendRamp))
        shaderBuf->c_layerBlendRamp = layerBlendRamp;

    float opacity;

    if (JSON_GetValue(mapEntry, "opacity", opacity))
        shaderBuf->c_opacity = opacity;

    Material_SetTintOverrides(mapEntry, "emissiveTint", shaderBuf->c_L0_emissiveTint);
    Material_SetTintOverrides(mapEntry, "albedoTint", shaderBuf->c_L0_albedoTint);
    Material_SetTintOverrides(mapEntry, "perfSpecColor", shaderBuf->c_L0_perfSpecColor);

    Material_SetUVOverrides(mapEntry, "uv1", shaderBuf->c_uv1);
    Material_SetUVOverrides(mapEntry, "uv2", shaderBuf->c_uv2);
    Material_SetUVOverrides(mapEntry, "uv3", shaderBuf->c_uv3);
    Material_SetUVOverrides(mapEntry, "uv4", shaderBuf->c_uv4);
    Material_SetUVOverrides(mapEntry, "uv5", shaderBuf->c_uv5);
}
*/


static std::string Material_GetUberPath(CPakFileBuilder* const pak, MaterialAsset_t* const matlAsset, const rapidjson::Value& mapEntry)
{
    const char* path; // is user hasn't specified an uber path, load the one from the material path.
    const bool hasPath = JSON_GetValue(mapEntry, "$uber", path);

    return Utils::VFormat("%s%s.uber", pak->GetAssetPath().c_str(), hasPath ? path : matlAsset->path.c_str());
}

// S21 SKNP CBufUberStatic is 608 B. S3 v15 sidecars are 512. The 96-byte tail is
// identical on every stock S21 SKNP of shaderSet 0xA5708059910DDC66 (304/304).
static const uint8_t s_s21SknpUberTail96[96] =
{
	0x00, 0x00, 0x40, 0x40, 0x00, 0x00, 0x40, 0x40,
	0x00, 0x00, 0x40, 0x40, 0x00, 0x00, 0x80, 0x3E,
	0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F,
	0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F,
	0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0x80, 0x3F,
	0x0C, 0xBB, 0x03, 0x3A, 0xCF, 0xA9, 0xA4, 0xBB,
	0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

template <typename MaterialShaderBuffer_t>
static void Material_AddUberData(CPakFileBuilder* const pak, MaterialAsset_t* const matlAsset, const rapidjson::Value& mapEntry,
    PakPageLump_s& uberBufChunk, size_t& staticBufSize, const int pageFlags = SF_CPU | SF_TEMP)
{
    const std::string uberPath = Material_GetUberPath(pak, matlAsset, mapEntry);
    BinaryIO uberFile;

    if (uberFile.Open(uberPath, BinaryIO::Mode_e::Read))
    {
        const size_t fileSize = static_cast<size_t>(uberFile.GetSize());
        // Stock debug and virtual-texture materials carry an empty static buffer.
        if (fileSize > 1024)
            Error("Uber \"%s\" is %zu bytes; expected 0..1024.\n", uberPath.c_str(), fileSize);

        uint8_t uberBytes[1024];
        memset(uberBytes, 0, sizeof(uberBytes));
        uberFile.Read(uberBytes, fileSize);
        staticBufSize = fileSize;

        // S21 static-buffer sizes; an S30 uber is authored at the S30 shader's size.
        if (matlAsset->assetVersion >= 23 && !pak->IsFlagSet(PF_S30))
        {
            const MaterialShaderType_e t = matlAsset->materialType;
            if ((t == PTCU || t == PTCS) && staticBufSize == 240)
            {
                Error("Particle uber \"%s\" is 240 bytes (newer season). S21 PTCU/PTCS is 144. Run tools/particle_uber/convert_particle_uber.py first.\n",
                    uberPath.c_str());
            }
            if ((t == SKNU || t == SKNP || t == SKNC) && staticBufSize == 512)
            {
                Warning("SKN uber \"%s\" is 512 bytes; S21 is 608. Padding stock SKNP tail.\n",
                    uberPath.c_str());
                memcpy(uberBytes + 512, s_s21SknpUberTail96, sizeof(s_s21SknpUberTail96));
                staticBufSize = 608;
            }
        }

        uberBufChunk = pak->CreatePageLump(sizeof(MaterialCPUHeader) + staticBufSize, pageFlags, 8);
        memcpy(uberBufChunk.data + sizeof(MaterialCPUHeader), uberBytes, staticBufSize);
    }
    else
    {
        Error("Failed to open uber asset \"%s\".\n", uberPath.c_str());

        // todo(amos): do we want this? without the uber, the material will always look incorrect/dark
        // when we fall back here. disabled the code for now in favor of an error as this prevents a
        // ton of confusion and questions from users when the material ends up looking incorrect.
        // 
        // Warning("Failed to open uber asset \"%s\"; using generic buffer\n", cpuPath.c_str());
        // 
        //staticBufSize = sizeof(MaterialShaderBuffer_t);
        //uberBufChunk = pak->CreateDataChunk(sizeof(MaterialCPUHeader) + staticBufSize, SF_CPU | SF_TEMP, 8);

        ///* SETUP DX SHADER BUF */
        //GenericShaderBuffer genericShaderBuf{};
        //Material_SetupDXBufferFromJson(&genericShaderBuf, mapEntry);

        //MaterialShaderBuffer_t shaderBuf;
        //genericShaderBuf.Generic(shaderBuf);
        ///* SETUP DX SHADER BUF */

        //memcpy(uberBufChunk.Data() + sizeof(MaterialCPUHeader), shaderBuf.AsCharPtr(), staticBufSize);
    }
}

extern bool ShaderSet_AutoAddShaderSet(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const int assetVersion);

static void Material_HandleShaderSet(CPakFileBuilder* const pak, const rapidjson::Value& mapEntry, MaterialAsset_t* const material)
{
    const char* shaderSetName = nullptr;
    material->shaderSet = Pak_ParseGuidFromMap(mapEntry, "shaderSet", "shader set", shaderSetName, true);

    if (shaderSetName)
        ShaderSet_AutoAddShaderSet(pak, material->shaderSet, shaderSetName,
            material->assetVersion == 12 ? 8 : pak->IsFlagSet(PF_S30) ? 15 : (material->assetVersion >= 23 ? 12 : 11));
}

extern bool TextureAnim_AutoAddTextureAnim(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath);

static void Material_HandleTextureAnimation(CPakFileBuilder* const pak, const rapidjson::Value& mapEntry, MaterialAsset_t* const material)
{
    const char* textureAnimName = nullptr;
    material->textureAnimation = Pak_ParseGuidFromMap(mapEntry, "$textureAnimation", "texture animation", textureAnimName, false);

    if (textureAnimName)
        TextureAnim_AutoAddTextureAnim(pak, material->textureAnimation, textureAnimName);
}

void MaterialAsset_t::FromJSON(const rapidjson::Value& mapEntry)
{
    this->materialTypeStr = JSON_GetValueRequired<const char*>(mapEntry, "shaderType");
    this->materialType = Material_ShaderTypeFromString(this->materialTypeStr, this->assetVersion);

    if (this->materialType == MaterialShaderType_e::_TYPE_INVALID)
        Error("Material shader type '%s' is unsupported.\n", this->materialTypeStr.c_str());

    // this only seems to be in apex? heavily affects how the buffers are setup
    // and which one is selected at Pak_LoadMaterialAsset(). The loader
    // also checks if this flag is '4' and materialType is 'PTCS'. The material
    // "particle/smoke/smoke_charge02_close" (PTCU) for instance, has this set
    // to 4, and 4 uses a different global buffer if this (flag & 253) != 0
    if (this->assetVersion >= 15)
        this->uberBufferFlags = (uint8_t)JSON_GetNumberRequired<int>(mapEntry, "uberBufferFlags");

    // material max dimensions
    this->width = (short)JSON_GetNumberRequired<int>(mapEntry, "width"); // Set material width.
    this->height = (short)JSON_GetNumberRequired<int>(mapEntry, "height"); // Set material height.
    this->depth = (short)JSON_GetNumberRequired<int>(mapEntry, "depth");

    // base material glue flags. defaults are flags used on most materials.
    this->flags = JSON_GetNumberRequired<uint32_t>(mapEntry, "glueFlags");
    this->flags2 = JSON_GetNumberRequired<uint32_t>(mapEntry, "glueFlags2");

    // the partial name of the material, e.g. "debug/debugempty" (without material/ and _<shaderType>.rpak)
    this->name = JSON_GetValueRequired<const char*>(mapEntry, "name");

    // surfaces are defined in scripts/surfaceproperties.txt or scripts/surfaceproperties.rson
    this->surface = JSON_GetValueRequired<const char*>(mapEntry, "surfaceProp");

    // used for blend materials and the like
    this->surface2 = JSON_GetValueRequired<const char*>(mapEntry, "surfaceProp2");

    // Set samplers properly. Responsible for texture stretching, tiling etc.
    if (assetVersion == 12)
        *(uint32_t*)this->samplers = JSON_GetNumberRequired<uint32_t>(mapEntry, "samplers");
    else // 15 uses 8 samplers, which is 64 bits total.
        *(uint64_t*)this->samplers = JSON_GetNumberRequired<uint64_t>(mapEntry, "samplers");

    // This seems to be set on all materials, i haven't it being used yet in
    // the engine by hardware breakpointing it. but given that it was
    // preinitialized in the pak file, and the possible fact that various
    // other flags might dictate when and if this gets used, it must be
    // provided by the user.
    this->features = JSON_GetNumberRequired<uint32_t>(mapEntry, "features");

    Material_SetDXStates(mapEntry, dxStates);

    // v23 byte-1:1 params (RSX export; raw bits). Optional -> 0 if absent (S3 v15 / older jsons).
    if (this->assetVersion >= 23)
    {
        uint64_t dxStateUnk28 = 0;
        JSON_ParseNumber(mapEntry, "dxStateUnk28", dxStateUnk28);
        memcpy(this->dxStates[0].unk_28, &dxStateUnk28, sizeof(this->dxStates[0].unk_28));

        JSON_ParseNumber(mapEntry, "unk_C0", this->v23_unk_C0);
        JSON_ParseNumber(mapEntry, "unk_CC", this->v23_unk_CC);
        JSON_ParseNumber(mapEntry, "unk_E8", this->v23_unk_E8);
        JSON_ParseNumber(mapEntry, "unk_EA", this->v23_unk_EC); // RSX names 0xEC "unk_EA"
        JSON_ParseNumber(mapEntry, "unk_84", this->v23_unk_84);
        JSON_ParseNumber(mapEntry, "unk_F0", this->v23_unk_F0);
    }
}

void Material_SetTitanfall2Preset(MaterialAsset_t* const material, const std::string& presetName)
{
    MaterialDXState_v15_t& dxState = material->dxStates[0];
    bool useDefaultBlendStates = true;

    if (presetName == "ironsight")
    {
        dxState.depthStencilFlags = DF_DEPTH_WRITE_MASK_ALL | DF_COMPARISON_LESS_EQUAL | DF_DEPTH_ENABLE; // 23
        dxState.rasterizerFlags = RF_CULL_BACK; // 6
    }
    else if (presetName == "epg_mag")
    {
        dxState.depthStencilFlags = DF_COMPARISON_LESS_EQUAL | DF_DEPTH_ENABLE; // 7
        dxState.rasterizerFlags = RF_CULL_BACK; // 6
    }
    else if (presetName == "hair")
    {
        dxState.depthStencilFlags = DF_COMPARISON_LESS_EQUAL | DF_DEPTH_ENABLE; // 7
        dxState.rasterizerFlags = RF_CULL_NONE; // 2
    }
    else if (presetName == "opaque")
    {
        useDefaultBlendStates = false;

        dxState.blendStates[0] = MaterialBlendState_t(false, false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0xF);
        dxState.blendStates[1] = MaterialBlendState_t(false, false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0xF);
        dxState.blendStates[2] = MaterialBlendState_t(false, false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0xF);
        dxState.blendStates[3] = MaterialBlendState_t(false, false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0x0);

        dxState.blendStateMask = 4;
    }
    else
    {
        Error("Unexpected preset name \"%s\".\n", presetName.c_str());
        return;
    }


    // most presets will want to use these blend states, so these are default
    if (useDefaultBlendStates)
    {
        // 0xF0138286
        dxState.blendStates[0] = MaterialBlendState_t(false, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0xF);
        // 0xF0138286
        dxState.blendStates[1] = MaterialBlendState_t(false, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0xF);
        // 0xF0008286
        dxState.blendStates[2] = MaterialBlendState_t(false, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 0xF);
        // 0x00138286
        dxState.blendStates[3] = MaterialBlendState_t(false, true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 0);

        dxState.blendStateMask = 5;
    }

    // copy all settings to the second dx state
    material->dxStates[1] = material->dxStates[0];
}

static void Material_OpenFile(CPakFileBuilder* const pak, const char* const assetPath, rapidjson::Document& document)
{
    const string fileName = Utils::ChangeExtension(pak->GetAssetPath() + assetPath, ".json");

    if (!JSON_ParseFromFile(fileName.c_str(), "material asset", document, true))
        Error("Failed to open material asset \"%s\".\n", fileName.c_str());
}

static void Material_InternalAddMaterialV12(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath,
    MaterialAsset_t& matlAsset, const rapidjson::Value& matEntry, const rapidjson::Value::ConstMemberIterator texturesIt, const size_t textureCount)
{
    PakAsset_t& asset = pak->BeginAsset(assetGuid, assetPath);

    // header data chunk and generic struct
    PakPageLump_s hdrChunk = pak->CreatePageLump(sizeof(MaterialAssetHeader_v12_t), SF_HEAD, 16);

    // some var declaration
    size_t textureRefSize = textureCount * sizeof(PakGuid_t); // size of the texture guid section.

    // !!!R2 SPECIFIC!!!
    {
        const size_t nameBufLen = matlAsset.name.length() + 1;
        PakPageLump_s nameChunk = pak->CreatePageLump(nameBufLen, SF_CPU | SF_DEV, 1);

        memcpy(nameChunk.data, matlAsset.name.c_str(), nameBufLen);
        std::replace(nameChunk.data, nameChunk.data + nameBufLen, '/', '\\');
        pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v12_t, materialName), nameChunk, 0);
    }

    if (matlAsset.materialType != _TYPE_LEGACY)
        Error("Material type '%s' is not supported on version 12 (Titanfall 2) assets.\n", matlAsset.materialTypeStr.c_str());

    const size_t surfaceProp1Size = !matlAsset.surface.empty() ? (matlAsset.surface.length() + 1) : 0;
    const size_t surfaceProp2Size = !matlAsset.surface2.empty() ? (matlAsset.surface2.length() + 1) : 0;

    const size_t dataBufSize = (textureRefSize * 2) + surfaceProp1Size + surfaceProp2Size;

    const char* presetValue;

    if (JSON_GetValue(matEntry, "$preset", presetValue))
    {
        // get presets for dxstate, derived from existing r2 materials
        Material_SetTitanfall2Preset(&matlAsset, presetValue);
    }

    // asset data
    PakPageLump_s dataChunk = pak->CreatePageLump(dataBufSize, SF_CPU, 8);

    char* dataBuf = dataChunk.data;

    if (textureCount)
    {
        Material_AddTextureRefs(pak, dataChunk, dataBuf, asset, texturesIt->value, 0);
        dataBuf += (textureRefSize * 2);
    }

    // write the surface names into the buffer
    if (surfaceProp1Size)
    {
        memcpy(dataBuf, matlAsset.surface.c_str(), surfaceProp1Size);
        dataBuf += surfaceProp1Size;
    }

    if (surfaceProp2Size)
    {
        memcpy(dataBuf, matlAsset.surface2.c_str(), surfaceProp2Size);
        dataBuf += surfaceProp2Size;
    }

    // ===============================
    // fill out the rest of the header

    size_t currentDataBufOffset = 0;

    pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v12_t, textureHandles), dataChunk, currentDataBufOffset);
    currentDataBufOffset += textureRefSize;

    pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v12_t, streamingTextureHandles), dataChunk, currentDataBufOffset);
    currentDataBufOffset += textureRefSize;

    if (surfaceProp1Size)
    {
        pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v12_t, surfaceProp), dataChunk, currentDataBufOffset);
        currentDataBufOffset += surfaceProp1Size;
    }

    if (surfaceProp2Size)
    {
        pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v12_t, surfaceProp2), dataChunk, currentDataBufOffset);
        currentDataBufOffset += surfaceProp2Size;
    }

    // register referenced assets (depth materials, colpass material, shader sets)

    Pak_RegisterGuidRefAtOffset(matlAsset.passMaterials[0], offsetof(MaterialAssetHeader_v12_t, passMaterials[0]), hdrChunk, asset);
    Pak_RegisterGuidRefAtOffset(matlAsset.passMaterials[1], offsetof(MaterialAssetHeader_v12_t, passMaterials[1]), hdrChunk, asset);
    Pak_RegisterGuidRefAtOffset(matlAsset.passMaterials[2], offsetof(MaterialAssetHeader_v12_t, passMaterials[2]), hdrChunk, asset);
    // NOTE: the colpass material is stored in the 4th slot, see comment in the
    // loop within function 'MaterialAsset_t::SetupDepthMaterials' for var `actualIdx`.
    Pak_RegisterGuidRefAtOffset(matlAsset.passMaterials[4], offsetof(MaterialAssetHeader_v12_t, passMaterials[3]), hdrChunk, asset);

    Pak_RegisterGuidRefAtOffset(matlAsset.shaderSet, offsetof(MaterialAssetHeader_v12_t, shaderSet), hdrChunk, asset);

    // write header now that we are done setting it up
    matlAsset.WriteToBuffer(hdrChunk.data);

    //////////////////////////////////////////
    /// cpu
    size_t dxStaticBufSize = 0;
    PakPageLump_s uberBufChunk;

    Material_AddUberData<MaterialShaderBufferV12>(pak, &matlAsset, matEntry, uberBufChunk, dxStaticBufSize);

    MaterialCPUHeader* cpuhdr = reinterpret_cast<MaterialCPUHeader*>(uberBufChunk.data);
    cpuhdr->dataSize = (uint32_t)dxStaticBufSize;
    cpuhdr->version = 3; // unsure what this value actually is but some cpu headers have
    // different values. the engine doesn't seem to use it however.

    pak->AddPointer(uberBufChunk, offsetof(MaterialCPUHeader, dataPtr), uberBufChunk, sizeof(MaterialCPUHeader));

    //////////////////////////////////////////

    asset.InitAsset(hdrChunk.GetPointer(), hdrChunk.size, uberBufChunk.GetPointer(), 12, AssetType::MATL);
    asset.SetHeaderPointer(hdrChunk.data);

    pak->FinishAsset();
}


// S30 materials carry their dxState in a shared material snapshot ('msnp', 64 bytes:
// the 48-byte dxState then the shaderset guid). Identical snapshots are one asset.
static PakGuid_t Material_AddSnapshotS30(CPakFileBuilder* const pak, const uint8_t* const v23)
{
    uint8_t snap[64] = {};
    memcpy(snap, v23 + 0x90, 48);

    // The two S21 depth-pass bits at dxState +0x20 are not S30 snapshot state.
    *reinterpret_cast<uint32_t*>(snap + 0x20) &= ~0xCu;

    // S30 draws the depth prepass into a depth-only D32 pass (render pass format 15).
    static const uint8_t s_noBlend[0x20] = {};
    if (memcmp(snap, s_noBlend, sizeof(s_noBlend)) == 0 && *reinterpret_cast<uint16_t*>(snap + 0x28) == 0)
        *reinterpret_cast<uint16_t*>(snap + 0x28) = 15;

    // S30 translucent snapshots repeat blend RT1 into RT7.
    if ((*reinterpret_cast<uint32_t*>(snap + 0x20) & 1) && *reinterpret_cast<uint32_t*>(snap + 0x1C) == 0)
        memcpy(snap + 0x1C, snap + 0x04, 4);

    memcpy(snap + 0x30, v23 + 0x58, sizeof(PakGuid_t));

    std::string key = "s21port/msnp/";
    for (const uint8_t b : snap)
        key += Utils::VFormat("%02x", b);

    const PakGuid_t guid = RTech::StringToGuid(key.c_str());

    if (pak->GetAssetByGuid(guid, nullptr, true))
        return guid;

    PakAsset_t& asset = pak->BeginAsset(guid, key.c_str());
    PakPageLump_s hdrChunk = pak->CreatePageLump(sizeof(snap), SF_HEAD, 8);
    memcpy(hdrChunk.data, snap, sizeof(snap));

    const PakGuid_t shaderSet = *reinterpret_cast<const PakGuid_t*>(snap + 0x30);
    Pak_RegisterGuidRefAtOffset(shaderSet, 0x30, hdrChunk, asset);

    asset.InitAsset(hdrChunk.GetPointer(), sizeof(snap), PagePtr_t::NullPtr(), 1, AssetType::MSNP);
    asset.SetHeaderPointer(hdrChunk.data);

    pak->FinishAsset();
    return guid;
}

// Bind point of "normalTexture" in the shaderset's pixel shader, 0xFF if it reads none.
static uint8_t Material_NormalSlotS30(CPakFileBuilder* const pak, const PakGuid_t shaderSetGuid)
{
    PakAsset_t* const set = pak->GetAssetByGuid(shaderSetGuid, nullptr, true);

    if (!set || !set->header)
        Error("Material shaderset 0x%llX is not in this pak; an S30 build ships every shaderset it uses.\n", shaderSetGuid);

    const PakGuid_t ps = reinterpret_cast<const ShaderSetAssetHeader_v12_t*>(set->header)->pixelShader;

    if (!ps)
        return 0xFF;

    PakAsset_t* const shader = pak->GetAssetByGuid(ps, nullptr, true);
    const ParsedDXShaderData_t* const parsed = shader ? reinterpret_cast<const ParsedDXShaderData_t*>(shader->PublicData()) : nullptr;

    if (!parsed)
        Error("Pixel shader 0x%llX of shaderset 0x%llX is not in this pak.\n", ps, shaderSetGuid);

    return parsed->normalTextureSlot;
}

// S21 v23 (256 bytes) -> S30 v23 (200 bytes). 0x10-0x7F is shared; the rest is
// re-laid out field by field, and the dxState leaves for the snapshot at 0x08.
static void Material_MapHeaderS30(CPakFileBuilder* const pak, const uint8_t* const v23, uint8_t* const s30, const PakGuid_t snapshot)
{
    const uint8_t uberBufferFlags = v23[0xCB];

    if (uberBufferFlags == 4)
        Error("Material: inline constant data (uberBufferFlags 4) has no S30 layout.\n");

    if (*reinterpret_cast<const uint16_t*>(v23 + 0xC8) > 0xFF)
        Error("Material: more than 255 texture animation frames.\n");

    if (*reinterpret_cast<const uint32_t*>(v23 + 0x84))
        Error("Material: S21 +0x84 is set; its S30 field is unknown.\n");

    memset(s30, 0, 200);
    memcpy(s30 + 0x08, &snapshot, sizeof(snapshot));
    memcpy(s30 + 0x10, v23 + 0x10, 0x74);
    memcpy(s30 + 0x84, v23 + 0x88, 8);

    const PakGuid_t shaderSet = *reinterpret_cast<const PakGuid_t*>(v23 + 0x58);
    s30[0x8D] = shaderSet ? Material_NormalSlotS30(pak, shaderSet) : 0xFF;

    // Bit 0x10 opts the material into the bindless batched draw, whose pixel shader reads
    // constants and textures through per-draw indices; converted S21 shaders bind them classically.
    s30[0x8E] = static_cast<uint8_t>(*reinterpret_cast<const uint32_t*>(v23 + 0xCC) & 0x2);

    memcpy(s30 + 0x90, v23 + 0xC0, 8);
    memcpy(s30 + 0x98, v23 + 0xEC, 4);
    s30[0x9C] = v23[0xC8];
    s30[0x9E] = v23[0xCA];
    s30[0x9F] = uberBufferFlags;
    memcpy(s30 + 0xA0, v23 + 0xE4, 4);
    memcpy(s30 + 0xA4, v23 + 0xE8, 4);
    memcpy(s30 + 0xA8, v23 + 0xD0, 8);
    memcpy(s30 + 0xB0, v23 + 0xD8, 8);
}

static bool Material_ReadS30Template(const rapidjson::Value& matEntry, uint8_t* const out)
{
    const char* const hex = JSON_GetValueOrDefault(matEntry, "$s30Template", static_cast<const char*>(nullptr));

    if (!hex)
        return false;

    if (strlen(hex) != MATL_S30_HEADER_SIZE * 2)
        Error("Material \"$s30Template\" must be %d hex characters (a %d-byte S30 header).\n", MATL_S30_HEADER_SIZE * 2, MATL_S30_HEADER_SIZE);

    for (size_t i = 0; i < MATL_S30_HEADER_SIZE; ++i)
    {
        unsigned int b = 0;
        if (sscanf_s(hex + i * 2, "%2x", &b) != 1)
            Error("Material \"$s30Template\" has a non-hex character at %zu.\n", i * 2);
        out[i] = static_cast<uint8_t>(b);
    }

    return true;
}

// Retail S30 template -> this material: 0x10-0x7B (identity, name, surfaces, pass materials,
// shaderset, texture arrays, sizes, samplers) and the texture animation come from the json;
// the snapshot and the S30-only fields stay the template's.
static void Material_MapHeaderS30Template(const uint8_t* const v23, const uint8_t* const templ, uint8_t* const s30)
{
    memcpy(s30, templ, MATL_S30_HEADER_SIZE);
    memcpy(s30 + 0x10, v23 + 0x10, 0x6C);
    memcpy(s30 + MATL_S30_TEXTURE_ANIMATION, v23 + 0xD0, 8);
}

static void Material_InternalAddMaterialV15(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, 
    MaterialAsset_t& matlAsset, const rapidjson::Value& matEntry, const rapidjson::Value::ConstMemberIterator texturesIt, const size_t textureCount)
{
    const bool s30 = pak->IsFlagSet(PF_S30);
    alignas(16) uint8_t v23Header[sizeof(MaterialAssetHeader_v15_t)] = {};
    PakGuid_t snapshot = 0;

    // "$s30Template": a retail S30 material header (200 bytes, hex) the material is authored on.
    // Its snapshot and every S30-only field are kept; the json supplies identity, textures and passes.
    uint8_t s30Template[MATL_S30_HEADER_SIZE] = {};
    const bool hasTemplate = s30 && Material_ReadS30Template(matEntry, s30Template);

    if (s30)
    {
        matlAsset.WriteToBuffer(reinterpret_cast<char*>(v23Header));
        snapshot = hasTemplate ? *reinterpret_cast<const PakGuid_t*>(s30Template + MATL_S30_SNAPSHOT)
                               : Material_AddSnapshotS30(pak, v23Header);
    }

    PakAsset_t& asset = pak->BeginAsset(assetGuid, assetPath);

    // header data chunk and generic struct
    PakPageLump_s hdrChunk = s30 ? pak->CreatePageLump(MATL_S30_HEADER_SIZE, SF_HEAD, 8)
                                 : pak->CreatePageLump(sizeof(MaterialAssetHeader_v15_t), SF_HEAD, 16);

    // some var declaration
    size_t textureRefSize = textureCount * sizeof(PakGuid_t); // size of the texture guid section.

    const size_t nameBufLen = matlAsset.name.length() + 1;

    const size_t surfaceProp1Size = !matlAsset.surface.empty() ? (matlAsset.surface.length() + 1) : 0;
    const size_t surfaceProp2Size = !matlAsset.surface2.empty() ? (matlAsset.surface2.length() + 1) : 0;

    const size_t alignedPathSize = IALIGN8(nameBufLen);
    const size_t dataBufSize = alignedPathSize + (textureRefSize * 2) + surfaceProp1Size + surfaceProp2Size;

    // asset data
    PakPageLump_s dataChunk = pak->CreatePageLump(dataBufSize, SF_CPU, 8);
    char* dataBuf = dataChunk.data;

    // write asset name into the start of the buffer
    memcpy(dataBuf, matlAsset.name.c_str(), nameBufLen);
    dataBuf += alignedPathSize;

    if (textureCount)
    {
        Material_AddTextureRefs(pak, dataChunk, dataBuf, asset, texturesIt->value, alignedPathSize);
        dataBuf += (textureRefSize * 2);
    }

    // write the surface names into the buffer
    if (surfaceProp1Size)
    {
        memcpy(dataBuf, matlAsset.surface.c_str(), surfaceProp1Size);
        dataBuf += surfaceProp1Size;
    }

    if (surfaceProp2Size)
    {
        memcpy(dataBuf, matlAsset.surface2.c_str(), surfaceProp2Size);
        dataBuf += surfaceProp2Size;
    }


    // ===============================
    // fill out the rest of the header

    size_t currentDataBufOffset = 0;

    pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v15_t, materialName), dataChunk, currentDataBufOffset);
    currentDataBufOffset += alignedPathSize;

    pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v15_t, textureHandles), dataChunk, currentDataBufOffset);
    currentDataBufOffset += textureRefSize;

    pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v15_t, streamingTextureHandles), dataChunk, currentDataBufOffset);
    currentDataBufOffset += textureRefSize;

    if (surfaceProp1Size)
    {
        pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v15_t, surfaceProp), dataChunk, currentDataBufOffset);
        currentDataBufOffset += surfaceProp1Size;
    }

    if (surfaceProp2Size)
    {
        pak->AddPointer(hdrChunk, offsetof(MaterialAssetHeader_v15_t, surfaceProp2), dataChunk, currentDataBufOffset);
        currentDataBufOffset += surfaceProp2Size;
    }

    // loop thru referenced assets (depth materials, colpass material)
    for (int i = 0; i < RENDER_PASS_MAT_COUNT; ++i)
    {
        const PakGuid_t guid = matlAsset.passMaterials[i];
        const size_t offset = offsetof(MaterialAssetHeader_v15_t, passMaterials[i]);

        Pak_RegisterGuidRefAtOffset(guid, offset, hdrChunk, asset);
    }

    Pak_RegisterGuidRefAtOffset(matlAsset.shaderSet, offsetof(MaterialAssetHeader_v15_t, shaderSet), hdrChunk, asset);
    // textureAnimation moved 0xF8 (v15) -> 0xD0 (v23); register at the version-correct offset so
    // the guidDesc points at the guid the engine actually reads (else guid-consistency error).
    Pak_RegisterGuidRefAtOffset(matlAsset.textureAnimation,
        s30 ? MATL_S30_TEXTURE_ANIMATION
            : matlAsset.assetVersion >= 23 ? offsetof(MaterialAssetHeader_v23_t, textureAnimation)
                                           : offsetof(MaterialAssetHeader_v15_t, textureAnimation),
        hdrChunk, asset);

    // write header now that we are done setting it up
    if (s30)
    {
        Pak_RegisterGuidRefAtOffset(snapshot, MATL_S30_SNAPSHOT, hdrChunk, asset);

        // AddPointer above already wrote the page pointers into the header; the mapping
        // rebuilds the header from the pointer-less v23 image, so put them back after it.
        static const size_t s_ptrFields[] = {
            offsetof(MaterialAssetHeader_v15_t, materialName), offsetof(MaterialAssetHeader_v15_t, surfaceProp),
            offsetof(MaterialAssetHeader_v15_t, surfaceProp2), offsetof(MaterialAssetHeader_v15_t, textureHandles),
            offsetof(MaterialAssetHeader_v15_t, streamingTextureHandles) };
        PagePtr_t ptrs[_countof(s_ptrFields)];
        for (size_t i = 0; i < _countof(s_ptrFields); ++i)
            memcpy(&ptrs[i], hdrChunk.data + s_ptrFields[i], sizeof(PagePtr_t));

        if (hasTemplate)
            Material_MapHeaderS30Template(v23Header, s30Template, reinterpret_cast<uint8_t*>(hdrChunk.data));
        else
            Material_MapHeaderS30(pak, v23Header, reinterpret_cast<uint8_t*>(hdrChunk.data), snapshot);

        for (size_t i = 0; i < _countof(s_ptrFields); ++i)
            memcpy(hdrChunk.data + s_ptrFields[i], &ptrs[i], sizeof(PagePtr_t));
    }
    else
        matlAsset.WriteToBuffer(hdrChunk.data);

    //////////////////////////////////////////
    /// cpu
    size_t dxStaticBufSize = 0;
    PakPageLump_s uberBufChunk;

    // An inline template (particles: every retail S30 one) keeps its constants in a permanent page the
    // header points at. The cpu-backed form instead gets a bindless constant slot that the particle
    // uncache path cannot release.
    const bool inlineUber = hasTemplate && s30Template[MATL_S30_UBER_FLAGS] == MATL_S30_UBER_INLINE;

    Material_AddUberData<MaterialShaderBufferV15>(pak, &matlAsset, matEntry, uberBufChunk, dxStaticBufSize,
        inlineUber ? SF_CPU : SF_CPU | SF_TEMP);

    MaterialCPUHeader* cpuhdr = reinterpret_cast<MaterialCPUHeader*>(uberBufChunk.data);
    cpuhdr->dataSize = (uint32_t)dxStaticBufSize;
    cpuhdr->version = 3; // unsure what this value actually is but some cpu headers have
                         // different values. the engine doesn't seem to use it however.

    // A retail template's cpu header value travels with it ("$s30CpuVersion").
    if (hasTemplate)
        cpuhdr->version = static_cast<uint32_t>(JSON_GetValueOrDefault(matEntry, "$s30CpuVersion", 3));

    pak->AddPointer(uberBufChunk, offsetof(MaterialCPUHeader, dataPtr), uberBufChunk, sizeof(MaterialCPUHeader));

    if (inlineUber)
        pak->AddPointer(hdrChunk, MATL_S30_INLINE_CPU, uberBufChunk, 0);

    //////////////////////////////////////////

    // S21 materials are asset version 23; their on-disk header is the same 256-byte
    // v15-family layout, so the only difference from v15 is the version field.
    asset.InitAsset(hdrChunk.GetPointer(), hdrChunk.size, inlineUber ? PagePtr_t::NullPtr() : uberBufChunk.GetPointer(),
        matlAsset.assetVersion, AssetType::MATL);
    asset.SetHeaderPointer(hdrChunk.data);

    pak->FinishAsset();
}

static bool Material_InternalAddMaterial(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value* const /*mapEntry*/, const int assetVersion)
{
    rapidjson::Document document;
    Material_OpenFile(pak, assetPath, document);

    rapidjson::Value::ConstMemberIterator texturesIt;
    const bool hasTextures = JSON_GetIterator(document, "$textures", JSONFieldType_e::kObject, texturesIt);

    const size_t textureCount = hasTextures
        ? Material_AddTextures(pak, document, texturesIt->value)
        : 0; // note: no error as materials without textures do exist.
             // typically, these are prepass/vsm/etc materials.

    MaterialAsset_t matlAsset{};
    matlAsset.assetVersion = assetVersion;
    matlAsset.guid = assetGuid;
    matlAsset.path = Utils::ChangeExtension(assetPath, "");

    Material_HandleShaderSet(pak, document, &matlAsset);
    Material_HandleTextureAnimation(pak, document, &matlAsset);

    matlAsset.FromJSON(document); // parse json inputs for matl header
    matlAsset.SetupDepthMaterials(pak, document);

    if (assetVersion == 12)
        Material_InternalAddMaterialV12(pak, assetGuid, assetPath, matlAsset, document, texturesIt, textureCount);
    else
        Material_InternalAddMaterialV15(pak, assetGuid, assetPath, matlAsset, document, texturesIt, textureCount);

    return true;
}

bool Material_AutoAddMaterial(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const int assetVersion)
{
    PakAsset_t* const existingAsset = pak->GetAssetByGuid(assetGuid, nullptr, true);

    if (existingAsset)
        return false; // already present in the pak; not added.

    Debug("Auto-adding 'matl' asset \"%s\".\n", assetPath);
    return Material_InternalAddMaterial(pak, assetGuid, assetPath, nullptr, assetVersion);
}

// VERSION 7
void Assets::AddMaterialAsset_v12(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    Material_InternalAddMaterial(pak, assetGuid, assetPath, &mapEntry, 12);
}

// VERSION 8
void Assets::AddMaterialAsset_v15(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    Material_InternalAddMaterial(pak, assetGuid, assetPath, &mapEntry, 15);
}

// S21-native (asset version 23). Same 256-byte v15-family header; only the asset
// version differs. Consumes RSX's material .json (+ raw .uber via $uber).
void Assets::AddMaterialAsset_v23(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    Material_InternalAddMaterial(pak, assetGuid, assetPath, &mapEntry, 23);
}

// S30 client material: the S21 v23 json, written as the 200-byte S30 header plus its snapshot.
void Assets::AddMaterialAsset_v23_S30(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
    Material_InternalAddMaterial(pak, assetGuid, assetPath, &mapEntry, 23);
}
