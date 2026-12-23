#include "pch.h"
#include "assets.h"
#include "public/shader.h"
#include "public/multishader.h"
#include "utils/dxutils.h"
#include "utils/jsonutils.h"
#include "utils/utils.h"

#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <sstream>

static void Shader_LoadFromMSW(CPakFileBuilder* const pak, const char* const assetPath, CMultiShaderWrapperIO::ShaderCache_t& shaderCache)
{
	const fs::path inputFilePath = pak->GetAssetPath() / fs::path(assetPath).replace_extension("msw");
	MSW_ParseFile(inputFilePath, shaderCache, MultiShaderWrapperFileType_e::SHADER);
}

template <typename ShaderAssetHeader_t>
static void Shader_CreateFromMSW(CPakFileBuilder* const pak, PakPageLump_s& cpuDataChunk, ParsedDXShaderData_t* const firstShaderData,
								const CMultiShaderWrapperIO::Shader_t* shader, PakPageLump_s& hdrChunk, ShaderAssetHeader_t* const hdr)
{
	const size_t numShaderBuffers = shader->entries.size();
	size_t totalShaderDataSize = 0;

	for (auto& it : shader->entries)
	{
		if (it.buffer == nullptr)
			continue;

		// If the shader type hasn't been found yet, parse this buffer and find out what we want to set it as.
		if (hdr->type == eShaderType::Invalid)
		{
			if (DXUtils::GetParsedShaderData(it.buffer, it.size, firstShaderData))
			{
				if (firstShaderData->foundFlags & SHDR_FOUND_RDEF)
				{
					hdr->type = static_cast<eShaderType>(firstShaderData->pakShaderType);
				}
			}
		}

		totalShaderDataSize += IALIGN(it.size, 8);
	}
	assert(totalShaderDataSize != 0);

	const int8_t entrySize = hdr->type == eShaderType::Vertex ? 24 : 16;

	// Size of the data that describes each shader bytecode buffer
	const size_t descriptorSize = numShaderBuffers * entrySize;

	const size_t shaderBufferChunkSize = descriptorSize + totalShaderDataSize;
	cpuDataChunk = pak->CreatePageLump(shaderBufferChunkSize, SF_CPU | SF_TEMP, 8);

	// Offset at which the next bytecode buffer will be written.
	// Initially starts at the end of the descriptors and then gets increased every time a buffer is written.
	size_t nextBytecodeBufferOffset = descriptorSize;

	for (size_t i = 0; i < numShaderBuffers; ++i)
	{
		const CMultiShaderWrapperIO::ShaderEntry_t& entry = shader->entries[i];

		ShaderByteCode_t* bc = reinterpret_cast<ShaderByteCode_t*>(cpuDataChunk.data + (i * entrySize));

		if (entry.buffer)
		{
			assert(entry.size > 0);

			// Register the data pointer at the byte code.
			pak->AddPointer(cpuDataChunk, (i * entrySize) + offsetof(ShaderByteCode_t, data), cpuDataChunk, nextBytecodeBufferOffset);
			bc->dataSize = entry.size;

			if (hdr->type == eShaderType::Vertex)
			{
				pak->AddPointer(cpuDataChunk, (i * entrySize) + offsetof(ShaderByteCode_t, inputSignatureBlob), cpuDataChunk, nextBytecodeBufferOffset);
				bc->inputSignatureBlobSize = bc->dataSize;
			}

			memcpy_s(cpuDataChunk.data + nextBytecodeBufferOffset, entry.size, entry.buffer, entry.size);
			nextBytecodeBufferOffset += IALIGN(entry.size, 8);
		}
		else
		{
			// Null shader
			if (entry.refIndex == UINT16_MAX)
			{
				// technically, these shaders can actually have a pointer to an empty dx bytecode buffer (with no actual bytecode from what i can tell?)
				// but the logic of the function that reads them should mean that the pointer is never accessed if entry.size is <= 0
			}
			else // Shader entry references another shader instead of defining its own buffer
			{
				bc->dataSize = ~entry.refIndex;
			}
		}
	}

	// unk_10 is the HW-shader array: v15 stride 24. Under-reserve overlaps shaderInputFlags
	// and the engine reads a stomped shader pointer as a vertex format. Two QWORDs of input flags follow.
	const size_t hwShaderStride = std::is_same_v<ShaderAssetHeader_t, ShaderAssetHeader_v15_t> ? 24 : 16;
	const size_t inputFlagsDataSize = numShaderBuffers * (2 * sizeof(uint64_t));
	const size_t reservedDataSize = numShaderBuffers * hwShaderStride;
	PakPageLump_s shaderInfoChunk = pak->CreatePageLump(reservedDataSize + inputFlagsDataSize, SF_CPU, 1);

	pak->AddPointer(hdrChunk, offsetof(ShaderAssetHeader_t, unk_10), shaderInfoChunk, 0);
	pak->AddPointer(hdrChunk, offsetof(ShaderAssetHeader_t, shaderInputFlags), shaderInfoChunk, reservedDataSize);

	uint64_t* const inputFlags = reinterpret_cast<uint64_t*>(shaderInfoChunk.data + reservedDataSize);
	size_t i = 0;

	// vertex shaders seem to have data every 8 bytes, unlike (seemingly) every other shader that only uses 8 out of every 16 bytes
	for (auto& it : shader->entries)
	{
		inputFlags[i] = it.flags[0];
		inputFlags[i+1] = it.flags[1];

		i+=2;
	}
}

static void Shader_SetupHeader(ShaderAssetHeader_v8_t* const hdr, const CMultiShaderWrapperIO::Shader_t* const shader)
{
	// Set to invalid so we can update it when a buffer is found, and detect that it has been set.
	hdr->type = eShaderType::Invalid;
	hdr->numShaderBuffers = static_cast<int>(shader->entries.size());
}

static void Shader_SetupHeader(ShaderAssetHeader_v12_t* const hdr, const CMultiShaderWrapperIO::Shader_t* const shader)
{
	// Set to invalid so we can update it when a buffer is found, and detect that it has been set.
	hdr->type = eShaderType::Invalid;
	memcpy_s(hdr->shaderFeatures, sizeof(hdr->shaderFeatures), shader->features, sizeof(shader->features));
}

static void Shader_SetupHeader(ShaderAssetHeader_v15_t* const hdr, const CMultiShaderWrapperIO::Shader_t* const shader)
{
	// Set to invalid so we can update it when a buffer is found, and detect that it has been set.
	hdr->type = eShaderType::Invalid;

	// Copy the 7 MSW feature bytes verbatim into envType + envOptScales.
	// These preserve the real env-permutation descriptors used at draw time.
	static_assert(offsetof(ShaderAssetHeader_v15_t, envOptScales) == offsetof(ShaderAssetHeader_v15_t, envType) + 1);
	memcpy_s(&hdr->envType, sizeof(hdr->envType) + sizeof(hdr->envOptScales), shader->features, sizeof(shader->features));

	// Reconcile the bytecode-buffer count:
	//   envType == MTLENVTYPE_CUSTOM_COUNT_N (1..17) -> count = N (literal)
	//   envType == MTLENVTYPE_MTLENVOPT   (0xFF/-1)  -> count derived from
	//       base = (envOptScales[0]!=0)+1; *2 per nonzero envOptScales[1..3]
	// MSW carries the count (numShaderDescriptors) but NOT the byte at +0x10
	// ("isReference"), so envType/envOptScales are kept as-is and +0x10 is reconstructed.
	const size_t n = shader->entries.size();
	assert(n > 0 && n < 0x7F);
	hdr->isReference = 0;

	if (hdr->envType == 0xFF) // MTLENVTYPE_MTLENVOPT
	{
		// +0x10 is a fourth count-doubler. Write it so the engine derives exactly n buffers;
		// a phantom walk past the array AVs in CreateVertexShader on DXBC bytes.
		size_t base = (hdr->envOptScales[0] != 0) + 1;
		if (hdr->envOptScales[1]) base *= 2;
		if (hdr->envOptScales[2]) base *= 2;
		if (hdr->envOptScales[3]) base *= 2;

		if (n == base)
		{
			hdr->isReference = 0;       // engine count = base = n
		}
		else if (n == base * 2)
		{
			// Engine count = base*2 = n. The VALUE is the debug-permutation index mask:
			// the S21 loader skips creating entries where
			// (isReference & entryIndex) != 0, i.e. the stripped/size-only debug half.
			// Respawn-genuine S21 paks use exactly n/2 (the top index bit); the old
			// constant 4 only masked correctly for 8-entry shaders.
			hdr->isReference = static_cast<uint8_t>(n / 2);
		}
		else
		{
			// Feature bytes inconsistent with the count (e.g. zero/lossy MSW export):
			// fall back to the engine's literal-count form (valid MTLENVTYPE_CUSTOM_COUNT_N).
			Warning("Shader v15: envOptScales derive %zu != count %zu; falling back to literal count.\n", base, n);
			hdr->envType = static_cast<uint8_t>(n);
			memset(hdr->envOptScales, 0, sizeof(hdr->envOptScales));
			hdr->isReference = 0;
		}
	}
	else if (hdr->envType != n)
	{
		// envType present but inconsistent (incl. envType==0 from a lossy MSW export):
		// force the literal-count form so the engine parses the right buffer count.
		Warning("Shader v15: envType %u != count %zu; forcing literal count.\n", hdr->envType, n);
		hdr->envType = static_cast<uint8_t>(n);
		memset(hdr->envOptScales, 0, sizeof(hdr->envOptScales));
	}

	// Defensive post-condition: re-derive the engine's buffer count from the FINAL header
	// fields and require it to equal n. A mismatch is the over-/under-iteration crash
	// waiting to happen -- fail loud at pack time instead of at shader create.
	{
		size_t engineCount;
		if (hdr->envType == 0xFF)
		{
			engineCount = (hdr->envOptScales[0] != 0) + 1;
			if (hdr->envOptScales[1]) engineCount *= 2;
			if (hdr->envOptScales[2]) engineCount *= 2;
			if (hdr->envOptScales[3]) engineCount *= 2;
			if (hdr->isReference)      engineCount *= 2;
		}
		else
		{
			engineCount = hdr->envType;
		}
		if (engineCount != n)
			Error("Shader v15: packed buffer-count %zu != actual %zu (envType=0x%02X isRef=%u); engine would over-/under-iterate.\n",
				engineCount, n, hdr->envType, hdr->isReference);
	}

	// Trailing fields: +0x28 = 0, +0x30 = 0xFFFFFFFF sentinel (not a pointer).
	hdr->unk_28 = 0;
	hdr->costInfo = 0xFFFFFFFFull;
}

template<typename ShaderAssetHeader_t>
static void Shader_InternalAddShader(CPakFileBuilder* const pak, const char* const assetPath, const CMultiShaderWrapperIO::Shader_t* const shader, 
									const PakGuid_t shaderGuid, const int assetVersion)
{
	PakAsset_t& asset = pak->BeginAsset(shaderGuid, assetPath);
	PakPageLump_s hdrChunk = pak->CreatePageLump(sizeof(ShaderAssetHeader_t), SF_HEAD, 8);

	ShaderAssetHeader_t* const hdr = reinterpret_cast<ShaderAssetHeader_t*>(hdrChunk.data);
	Shader_SetupHeader(hdr, shader);

	if (pak->IsFlagSet(PF_KEEP_DEV))
	{
		const char* const targetName = shader->name.length() > 0 ? shader->name.c_str() : assetPath;

		char pathStem[PAK_MAX_STEM_PATH];
		const size_t stemLen = Pak_ExtractAssetStem(targetName, pathStem, sizeof(pathStem), "shader");

		if (stemLen > 0)
		{
			PakPageLump_s nameChunk = pak->CreatePageLump(stemLen + 1, SF_CPU | SF_DEV, 1);
			memcpy(nameChunk.data, pathStem, stemLen + 1);

			pak->AddPointer(hdrChunk, offsetof(ShaderAssetHeader_t, name), nameChunk, 0);
		}
	}

	ParsedDXShaderData_t* const shaderData = new ParsedDXShaderData_t;
	PakPageLump_s dataChunk;

	Shader_CreateFromMSW(pak, dataChunk, shaderData, shader, hdrChunk, hdr);
	// =======================================

	asset.InitAsset(
		hdrChunk.GetPointer(), sizeof(ShaderAssetHeader_t),
		dataChunk.GetPointer(), assetVersion, AssetType::SHDR);

	asset.SetHeaderPointer(hdrChunk.data);
	asset.SetPublicData(shaderData);

	pak->FinishAsset();
}

static void Shader_AddShaderV8(CPakFileBuilder* const pak, const char* const assetPath, const CMultiShaderWrapperIO::Shader_t* const shader, const PakGuid_t shaderGuid)
{
	Shader_InternalAddShader<ShaderAssetHeader_v8_t>(pak, assetPath, shader, shaderGuid, 8);
}

static void Shader_AddShaderV12(CPakFileBuilder* const pak, const char* const assetPath, const CMultiShaderWrapperIO::Shader_t* const shader, const PakGuid_t shaderGuid)
{
	Shader_InternalAddShader<ShaderAssetHeader_v12_t>(pak, assetPath, shader, shaderGuid, 12);
}

static void Shader_AddShaderV15(CPakFileBuilder* const pak, const char* const assetPath, const CMultiShaderWrapperIO::Shader_t* const shader, const PakGuid_t shaderGuid)
{
	Shader_InternalAddShader<ShaderAssetHeader_v15_t>(pak, assetPath, shader, shaderGuid, 15);
}

// Child/reference shader (v15): no cpu bytecode of its own. It carries the PARENT
// shader's guid in the unk_10 slot (+0x18), which the engine resolves at load via
// FindAssetByGUID to share the parent's bytecode. Verified against the shipping district
// children (type=SHADER_TYPE_INVALID(9), shaderIterationMode=1, no relocations,
// costInfo=0xFFFFFFFF sentinel). Not expressible via MSW, so packed from the manifest.
static void Shader_AddChildShaderV15(CPakFileBuilder* const pak, const char* const assetPath, const PakGuid_t shaderGuid, const PakGuid_t parentGuid)
{
	PakAsset_t& asset = pak->BeginAsset(shaderGuid, assetPath);
	PakPageLump_s hdrChunk = pak->CreatePageLump(sizeof(ShaderAssetHeader_v15_t), SF_HEAD, 8);

	ShaderAssetHeader_v15_t* const hdr = reinterpret_cast<ShaderAssetHeader_v15_t*>(hdrChunk.data);

	hdr->type = static_cast<eShaderType>(9); // SHADER_TYPE_INVALID
	hdr->shaderIterationMode = 1;
	hdr->costInfo = 0xFFFFFFFFull;

	// write the raw parent guid into the unk_10 slot, then register it as a guid
	// dependency (raw guid ref, not a page pointer -- matches shaderset VS/PS refs).
	memcpy(&hdr->unk_10, &parentGuid, sizeof(PakGuid_t));
	Pak_RegisterGuidRefAtOffset(parentGuid, offsetof(ShaderAssetHeader_v15_t, unk_10), hdrChunk, asset);

	asset.InitAsset(
		hdrChunk.GetPointer(), sizeof(ShaderAssetHeader_v15_t),
		PagePtr_t::NullPtr(), 15, AssetType::SHDR);
	asset.SetHeaderPointer(hdrChunk.data);

	pak->FinishAsset();
}


static bool Shader_ReadDXIL(const fs::path& path, std::vector<char>& out)
{
	std::ifstream file(path, std::ios::binary | std::ios::ate);

	if (!file.is_open())
		return false;

	out.resize(static_cast<size_t>(file.tellg()));
	file.seekg(0);
	file.read(out.data(), out.size());

	return file.good() && out.size() > 0;
}

// Vertex input semantic table the S30 loader builds the input layout from:
// per ISG1 element {len, index, NAME} upper-cased, then a terminating zero.
static std::vector<char> Shader_BuildSemanticTable(const std::vector<char>& dxil, const PakGuid_t guid)
{
	uint32_t sigSize = 0;
	const char* const sig = DXUtils::FindContainerPart(dxil.data(), dxil.size(), MAKEFOURCC('I', 'S', 'G', '1'), &sigSize);

	if (!sig || sigSize < 8)
		Error("Shader 0x%llX: converted vertex shader has no ISG1 part.\n", guid);

	const uint32_t count = *reinterpret_cast<const uint32_t*>(sig);
	std::vector<char> table;

	for (uint32_t i = 0; i < count; ++i)
	{
		const size_t element = 8 + 32 * static_cast<size_t>(i);

		if (element + 32 > sigSize)
			Error("Shader 0x%llX: ISG1 element %u is truncated.\n", guid, i);

		const uint32_t nameOffset = *reinterpret_cast<const uint32_t*>(sig + element + 4);
		const uint32_t semanticIndex = *reinterpret_cast<const uint32_t*>(sig + element + 8);

		if (nameOffset >= sigSize)
			Error("Shader 0x%llX: ISG1 element %u names outside the part.\n", guid, i);

		const size_t nameLen = strnlen(sig + nameOffset, sigSize - nameOffset);

		if (nameLen == 0 || nameLen > UINT8_MAX || semanticIndex > UINT8_MAX)
			Error("Shader 0x%llX: ISG1 element %u has an unusable semantic.\n", guid, i);

		table.push_back(static_cast<char>(nameLen));
		table.push_back(static_cast<char>(semanticIndex));

		for (size_t c = 0; c < nameLen; ++c)
			table.push_back(static_cast<char>(toupper(static_cast<unsigned char>(sig[nameOffset + c]))));
	}

	table.push_back(0);
	return table;
}

struct ShaderSlotS30_t
{
	enum Kind_e { kData, kNull, kAlias } kind;
	int sourceIndex; // S21 entry the slot comes from (input flags, DXIL file name)
	int aliasTarget;
	std::vector<char> dxil;
};

// Writes one shdr v21 asset. flags holds one 16-byte input-flags record per slot.
static void Shader_EmitV21Asset(CPakFileBuilder* const pak, const char* const assetPath, const PakGuid_t shaderGuid,
	const eShaderType type, const int variantStride, const int pathStride, ParsedDXShaderData_t* const parsed,
	const std::vector<ShaderSlotS30_t>& slots, const std::vector<std::array<uint8_t, 16>>& flags)
{
	const size_t count = slots.size();

	PakAsset_t& asset = pak->BeginAsset(shaderGuid, assetPath);
	PakPageLump_s hdrChunk = pak->CreatePageLump(sizeof(ShaderAssetHeader_v21_t), SF_HEAD, 8);
	ShaderAssetHeader_v21_t* const hdr = reinterpret_cast<ShaderAssetHeader_v21_t*>(hdrChunk.data);

	hdr->type = type;
	hdr->envType = 0xFF;
	hdr->variantStride = static_cast<uint8_t>(variantStride);
	hdr->dims[1] = static_cast<uint8_t>(pathStride);
	hdr->srvComboBits = type == eShaderType::Pixel ? parsed->srvComboBits : type == eShaderType::Vertex ? parsed->vertexSrvComboBits : 0;

	PakPageLump_s hwChunk = pak->CreatePageLump(24 * count, SF_CPU, 8);
	PakPageLump_s flagsChunk = pak->CreatePageLump(16 * count, SF_CPU, 8);
	PakPageLump_s costChunk = pak->CreatePageLump(4 * count, SF_CPU, 4);

	for (size_t k = 0; k < count; ++k)
		memcpy(flagsChunk.data + 16 * k, flags[k].data(), 16);

	pak->AddPointer(hdrChunk, offsetof(ShaderAssetHeader_v21_t, hwShaders), hwChunk, 0);
	pak->AddPointer(hdrChunk, offsetof(ShaderAssetHeader_v21_t, shaderInputFlags), flagsChunk, 0);
	pak->AddPointer(hdrChunk, offsetof(ShaderAssetHeader_v21_t, costInfo), costChunk, 0);

	const size_t entrySize = type == eShaderType::Vertex ? 24 : 16;
	std::vector<std::vector<char>> semanticTables(count);
	size_t dataSize = count * entrySize;

	for (size_t k = 0; k < count; ++k)
	{
		if (slots[k].kind != ShaderSlotS30_t::kData)
			continue;

		dataSize = IALIGN(dataSize, 16) + slots[k].dxil.size();

		if (type == eShaderType::Vertex)
		{
			semanticTables[k] = Shader_BuildSemanticTable(slots[k].dxil, shaderGuid);
			dataSize = IALIGN(dataSize, 8) + semanticTables[k].size();
		}
	}

	PakPageLump_s cpuChunk = pak->CreatePageLump(dataSize, SF_CPU | SF_TEMP, 16);
	size_t cursor = count * entrySize;

	for (size_t k = 0; k < count; ++k)
	{
		ShaderByteCode_t* const bc = reinterpret_cast<ShaderByteCode_t*>(cpuChunk.data + k * entrySize);
		const ShaderSlotS30_t& slot = slots[k];

		if (slot.kind == ShaderSlotS30_t::kAlias)
		{
			bc->dataSize = ~static_cast<uint32_t>(slot.aliasTarget);
			continue;
		}

		if (slot.kind == ShaderSlotS30_t::kNull)
			continue;

		cursor = IALIGN(cursor, 16);
		memcpy(cpuChunk.data + cursor, slot.dxil.data(), slot.dxil.size());
		pak->AddPointer(cpuChunk, k * entrySize + offsetof(ShaderByteCode_t, data), cpuChunk, cursor);
		bc->dataSize = static_cast<uint32_t>(slot.dxil.size());
		cursor += slot.dxil.size();

		if (type == eShaderType::Vertex)
		{
			cursor = IALIGN(cursor, 8);
			memcpy(cpuChunk.data + cursor, semanticTables[k].data(), semanticTables[k].size());
			pak->AddPointer(cpuChunk, k * entrySize + offsetof(ShaderByteCode_t, inputSignatureBlob), cpuChunk, cursor);
			bc->inputSignatureBlobSize = static_cast<uint32_t>(semanticTables[k].size());
			cursor += semanticTables[k].size();
		}
	}

	asset.InitAsset(hdrChunk.GetPointer(), sizeof(ShaderAssetHeader_v21_t), cpuChunk.GetPointer(), 21, AssetType::SHDR);
	asset.SetHeaderPointer(hdrChunk.data);
	asset.SetPublicData(parsed);

	pak->FinishAsset();
}

// S21 -> S30 permutation layout: the S30 table keeps one entry per variant (S21 entry
// variant * variantStride), and a pixel shader with converted vertex-pulling variants gets
// a second path of the same size. Bytecode is the DXIL the shader converter wrote per kept entry.
static void Shader_AddShaderV21(CPakFileBuilder* const pak, const char* const assetPath, const CMultiShaderWrapperIO::Shader_t* const shader, const PakGuid_t shaderGuid)
{
	const std::string& dxilDir = pak->GetBuildSettings()->GetS30ShaderDir();

	if (dxilDir.empty())
		Error("Shader 0x%llX: an S30 build needs \"s30ShaderDir\" (the converted DXIL).\n", shaderGuid);

	const uint8_t envType = shader->features[0];
	const unsigned char* const scales = &shader->features[1];

	if (envType != 0xFF)
		Error("Shader 0x%llX: literal entry count %u has no S30 layout.\n", shaderGuid, envType);

	if (scales[2] || scales[3])
		Error("Shader 0x%llX: S21 dims 2/3 are set (%02X %02X); no S30 layout carries them.\n", shaderGuid, scales[2], scales[3]);

	const int variantStride = scales[0];
	const int variants = (variantStride != 0) + 1;
	const auto& entries = shader->entries;

	ParsedDXShaderData_t* const parsed = new ParsedDXShaderData_t{};
	eShaderType type = eShaderType::Invalid;

	for (const auto& e : entries)
	{
		if (e.buffer && DXUtils::GetParsedShaderData(e.buffer, e.size, parsed) && (parsed->foundFlags & SHDR_FOUND_RDEF))
		{
			type = static_cast<eShaderType>(parsed->pakShaderType);
			break;
		}
	}

	if (type == eShaderType::Invalid)
		Error("Shader 0x%llX: no entry carries reflection data.\n", shaderGuid);

	auto dxilPath = [&](const int index, const bool pulled) {
		return fs::path(dxilDir) / Utils::VFormat("0x%016llX_%d%s.dxil", shaderGuid, index, pulled ? "p" : "");
	};

	std::vector<ShaderSlotS30_t> slots;

	for (int v = 0; v < variants; ++v)
	{
		const int i21 = v * variantStride;

		if (i21 >= static_cast<int>(entries.size()))
			Error("Shader 0x%llX: variant %d entry %d is past the %zu S21 entries.\n", shaderGuid, v, i21, entries.size());

		const auto& e = entries[i21];
		ShaderSlotS30_t slot{ ShaderSlotS30_t::kData, i21, 0, {} };

		if (!e.buffer)
		{
			if (e.refIndex == UINT16_MAX)
				slot.kind = ShaderSlotS30_t::kNull;
			else
			{
				const int target = e.refIndex;

				if (!variantStride || target % variantStride || target / variantStride >= v)
					Error("Shader 0x%llX: entry %d aliases %d, outside the kept variants.\n", shaderGuid, i21, target);

				slot.kind = ShaderSlotS30_t::kAlias;
				slot.aliasTarget = target / variantStride;
			}
		}
		else if (!Shader_ReadDXIL(dxilPath(i21, false), slot.dxil))
			Error("Shader 0x%llX: missing converted DXIL \"%s\".\n", shaderGuid, dxilPath(i21, false).string().c_str());

		slots.push_back(std::move(slot));
	}

	int realEntries = 0, pulledEntries = 0;

	for (const auto& slot : slots)
	{
		if (slot.kind == ShaderSlotS30_t::kData)
		{
			realEntries++;
			pulledEntries += fs::exists(dxilPath(slot.sourceIndex, true));
		}
	}

	if (pulledEntries && (type != eShaderType::Pixel || pulledEntries != realEntries))
		Error("Shader 0x%llX: vertex-pulling DXIL exists for %d of %d entries.\n", shaderGuid, pulledEntries, realEntries);

	const int pathStride = pulledEntries ? variants : 0;

	if (pathStride)
	{
		for (int v = 0; v < variants; ++v)
		{
			ShaderSlotS30_t slot = slots[v];

			if (slot.kind == ShaderSlotS30_t::kAlias)
				slot.aliasTarget += pathStride;
			else if (slot.kind == ShaderSlotS30_t::kData && !Shader_ReadDXIL(dxilPath(slot.sourceIndex, true), slot.dxil))
				Error("Shader 0x%llX: unreadable \"%s\".\n", shaderGuid, dxilPath(slot.sourceIndex, true).string().c_str());

			slots.push_back(std::move(slot));
		}
	}

	if (type == eShaderType::Pixel && !parsed->unknownComboTexture.empty())
		Error("Shader 0x%llX: texture \"%s\" has no SRV combo bit.\n", shaderGuid, parsed->unknownComboTexture.c_str());

	std::vector<std::array<uint8_t, 16>> flags(slots.size());

	// A vertex-pulling (path 1) entry carries its path-0 twin's input flags plus these bits.
	constexpr uint64_t pulledInputFlags = 0x0700000000000004ull;

	for (size_t k = 0; k < slots.size(); ++k)
	{
		memcpy(flags[k].data(), entries[slots[k].sourceIndex].flags, 16);

		if (pathStride && k >= static_cast<size_t>(pathStride))
			*reinterpret_cast<uint64_t*>(flags[k].data()) |= pulledInputFlags;
	}

	Shader_EmitV21Asset(pak, assetPath, shaderGuid, type, variantStride, pathStride, parsed, slots, flags);
}

bool Shader_AutoAddShader(CPakFileBuilder* const pak, const char* const assetPath, const CMultiShaderWrapperIO::Shader_t* const shader, const PakGuid_t shaderGuid, const int shaderAssetVersion)
{
	PakAsset_t* const existingAsset = pak->GetAssetByGuid(shaderGuid, nullptr, true);

	if (existingAsset)
		return false;

	Debug("Auto-adding 'shdr' asset \"%s\".\n", assetPath);

	switch (shaderAssetVersion)
	{
	case 8:  Shader_AddShaderV8(pak, assetPath, shader, shaderGuid); break;
	case 15: Shader_AddShaderV15(pak, assetPath, shader, shaderGuid); break;
	case 21: Shader_AddShaderV21(pak, assetPath, shader, shaderGuid); break;
	default: Shader_AddShaderV12(pak, assetPath, shader, shaderGuid); break;
	}

	return true;
}

void Assets::AddShaderAsset_v8(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
	UNUSED(mapEntry);
	CMultiShaderWrapperIO::ShaderCache_t cache = {};

	Shader_LoadFromMSW(pak, assetPath, cache);
	Shader_AddShaderV8(pak, assetPath, cache.shader, assetGuid);
}

void Assets::AddShaderAsset_v12(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
	UNUSED(mapEntry);
	CMultiShaderWrapperIO::ShaderCache_t cache = {};

	Shader_LoadFromMSW(pak, assetPath, cache);
	Shader_AddShaderV12(pak, assetPath, cache.shader, assetGuid);
}

void Assets::AddShaderAsset_v15(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
	// Child/reference shaders have no bytecode (no MSW) -- the manifest supplies a
	// "$parentShader" guid instead, and we emit a header-only child shader.
	const PakGuid_t parentShader = Pak_ParseGuid(mapEntry, "$parentShader");
	if (parentShader != 0)
	{
		Shader_AddChildShaderV15(pak, assetPath, assetGuid, parentShader);
		return;
	}

	CMultiShaderWrapperIO::ShaderCache_t cache = {};

	Shader_LoadFromMSW(pak, assetPath, cache);
	Shader_AddShaderV15(pak, assetPath, cache.shader, assetGuid);
}

static std::string Shader_QuoteArg(const std::string& arg)
{
	if (arg.find('"') != std::string::npos)
		Error("Path \"%s\" contains a quote and cannot be passed to the shader compiler.\n", arg.c_str());

	return "\"" + arg + "\"";
}

// Runs a tool without a shell; stdout and stderr go to logPath.
static void Shader_RunTool(const std::string& commandLine, const fs::path& logPath)
{
	SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
	HANDLE log = CreateFileA(logPath.string().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

	if (log == INVALID_HANDLE_VALUE)
		Error("Failed to create tool log \"%s\".\n", logPath.string().c_str());

	STARTUPINFOA si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = log;
	si.hStdError = log;

	PROCESS_INFORMATION pi{};
	std::string cmd = commandLine;
	const BOOL started = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
	CloseHandle(log);

	if (!started)
		Error("Failed to start the shader compiler (error %lu).\n", GetLastError());

	WaitForSingleObject(pi.hProcess, INFINITE);

	DWORD exitCode = 1;
	GetExitCodeProcess(pi.hProcess, &exitCode);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	if (exitCode != 0)
		Error("Shader compiler exited with %lu (log: %s).\n", exitCode, logPath.string().c_str());
}

// Reads a dxc -dumpbin listing: every bound resource must be a constant buffer.
static void Shader_CheckAuthoredBindings(const fs::path& listingPath, const PakGuid_t shaderGuid)
{
	std::ifstream listing(listingPath);
	std::string line;
	bool inTable = false;
	bool inRows = false;

	while (std::getline(listing, line))
	{
		if (!inTable)
		{
			inTable = line.rfind("; Resource Bindings:", 0) == 0;
			continue;
		}

		std::istringstream row(line.size() > 1 ? line.substr(1) : std::string());
		std::string name, kind;

		if (!(row >> name >> kind))
		{
			if (inRows)
				break;

			continue;
		}

		if (name[0] == '-')
		{
			inRows = true;
			continue;
		}

		if (inRows && kind != "cbuffer")
			Error("Shader 0x%llX binds \"%s\" as %s; authored S30 shaders bind constant buffers only.\n", shaderGuid, name.c_str(), kind.c_str());
	}
}

// Compiles an authored S30 shader from HLSL with the "s30Dxc" compiler and returns its signed DXIL.
static std::vector<char> Shader_CompileAuthoredS30(CPakFileBuilder* const pak, const rapidjson::Value& mapEntry, const PakGuid_t shaderGuid, eShaderType& outType)
{
	const char* hlsl = nullptr;

	if (!JSON_GetValue(mapEntry, "$hlsl", hlsl))
		Error("Shader 0x%llX: an authored S30 shader needs \"$hlsl\".\n", shaderGuid);

	const char* const entry = JSON_GetValueOrDefault(mapEntry, "$hlslEntry", static_cast<const char*>("main"));
	const char* const stage = JSON_GetValueOrDefault(mapEntry, "$hlslStage", static_cast<const char*>(""));

	const char* profile = nullptr;

	if (!_stricmp(stage, "vs"))
	{
		outType = eShaderType::Vertex;
		profile = "vs_6_0";
	}
	else if (!_stricmp(stage, "ps"))
	{
		outType = eShaderType::Pixel;
		profile = "ps_6_0";
	}
	else
		Error("Shader 0x%llX: \"$hlslStage\" must be \"vs\" or \"ps\".\n", shaderGuid);

	if (!*entry)
		Error("Shader 0x%llX: \"$hlslEntry\" is empty.\n", shaderGuid);

	for (const char* c = entry; *c; ++c)
	{
		if (!isalnum(static_cast<unsigned char>(*c)) && *c != '_')
			Error("Shader 0x%llX: \"$hlslEntry\" \"%s\" is not an identifier.\n", shaderGuid, entry);
	}

	const std::string& dxc = pak->GetBuildSettings()->GetS30DxcPath();

	if (dxc.empty())
		Error("Shader 0x%llX: an authored S30 shader needs the \"s30Dxc\" build setting.\n", shaderGuid);

	const fs::path assetDir = pak->GetAssetPath();
	const fs::path source = assetDir / hlsl;

	if (!fs::exists(source))
		Error("Shader 0x%llX: HLSL source \"%s\" is missing.\n", shaderGuid, source.string().c_str());

	const fs::path outDir = pak->GetBuildSettings()->GetOutputPath();
	const std::string stem = Utils::VFormat("0x%016llX_%s", shaderGuid, stage);
	const fs::path dxilPath = outDir / (stem + ".dxil");
	const fs::path logPath = outDir / (stem + ".log");
	const fs::path dumpPath = outDir / (stem + ".dump");

	Shader_RunTool(Shader_QuoteArg(dxc) + " -nologo -T " + profile + " -E " + entry + " -I " + Shader_QuoteArg(assetDir.string())
		+ " -Fo " + Shader_QuoteArg(dxilPath.string()) + " " + Shader_QuoteArg(source.string()), logPath);

	std::vector<char> dxil;

	if (!Shader_ReadDXIL(dxilPath, dxil))
		Error("Shader 0x%llX: the compiler wrote no DXIL (log: %s).\n", shaderGuid, logPath.string().c_str());

	Shader_RunTool(Shader_QuoteArg(dxc) + " -dumpbin " + Shader_QuoteArg(dxilPath.string()), dumpPath);
	Shader_CheckAuthoredBindings(dumpPath, shaderGuid);

	uint32_t hashSize = 0;
	const char* const hash = DXUtils::FindContainerPart(dxil.data(), dxil.size(), MAKEFOURCC('H', 'A', 'S', 'H'), &hashSize);

	if (!hash || hashSize < 20 || std::all_of(hash + 4, hash + 20, [](const char c) { return c == 0; }))
		Error("Shader 0x%llX: the compiled DXIL is unsigned; dxil.dll must sit beside \"%s\".\n", shaderGuid, dxc.c_str());

	std::error_code removeError;
	fs::remove(dxilPath, removeError);
	fs::remove(logPath, removeError);
	fs::remove(dumpPath, removeError);

	return dxil;
}

// Authored S30 shader: one entry, no variants, no vertex-pulling path. Input flags stay zero,
// since an S30 vertex shader declares its inputs through the semantic table.
static void Shader_AddAuthoredV21(CPakFileBuilder* const pak, const char* const assetPath, const PakGuid_t shaderGuid, const rapidjson::Value& mapEntry)
{
	eShaderType type = eShaderType::Invalid;

	std::vector<ShaderSlotS30_t> slots(1);
	slots[0].kind = ShaderSlotS30_t::kData;
	slots[0].sourceIndex = 0;
	slots[0].aliasTarget = 0;
	slots[0].dxil = Shader_CompileAuthoredS30(pak, mapEntry, shaderGuid, type);

	ParsedDXShaderData_t* const parsed = new ParsedDXShaderData_t{};
	parsed->pakShaderType = static_cast<uint8_t>(type);

	const std::vector<std::array<uint8_t, 16>> flags(slots.size());
	Shader_EmitV21Asset(pak, assetPath, shaderGuid, type, 0, 0, parsed, slots, flags);
}

// S30 has no child shaders: a child is written as a full copy of its parent's
// bytecode under its own guid. The parent is staged beside it as 0x<guid>.msw.
void Assets::AddShaderAsset_v21(CPakFileBuilder* const pak, const PakGuid_t assetGuid, const char* const assetPath, const rapidjson::Value& mapEntry)
{
	const char* hlsl = nullptr;

	if (JSON_GetValue(mapEntry, "$hlsl", hlsl))
	{
		Shader_AddAuthoredV21(pak, assetPath, assetGuid, mapEntry);
		return;
	}

	const PakGuid_t parentShader = Pak_ParseGuid(mapEntry, "$parentShader");
	std::string sourcePath = assetPath;

	if (parentShader != 0)
		sourcePath = (fs::path(assetPath).parent_path() / Utils::VFormat("0x%016llX", parentShader)).generic_string();

	CMultiShaderWrapperIO::ShaderCache_t cache = {};

	Shader_LoadFromMSW(pak, sourcePath.c_str(), cache);
	Shader_AddShaderV21(pak, assetPath, cache.shader, assetGuid);
}
