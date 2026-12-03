#include "nvse/PluginAPI.h"
#include "nvse/CommandTable.h"
#include "nvse/GameAPI.h"
#include "nvse/ParamInfos.h"
#include "nvse/GameObjects.h"
#include "nvse/GameData.h"
#include "nvse/GameForms.h"
#include "nvse/SafeWrite.h"
#include "json.hpp"

#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <cstdlib>

IDebugLog		gLog("NVSD_Native.log");
PluginHandle	g_pluginHandle = kPluginHandle_Invalid;

NVSEMessagingInterface* g_messagingInterface{};
NVSEInterface* g_nvseInterface{};

// Armazenamento em memória das traduções
static std::unordered_map<UInt32, std::vector<std::string>> g_infoResponses;
static std::unordered_map<UInt32, std::string>              g_infoPrompts;
static std::unordered_map<UInt32, std::string>              g_lscrDescriptions;
static std::unordered_map<UInt32, std::vector<std::string>> g_messageButtons;

// ============================================================================
// UTILITÁRIOS DE STRING E RESOLUÇÃO DE FORMID
// ============================================================================

static std::string ToLowerStr(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

static std::string Utf8ToWin1252(const std::string& utf8)
{
	if (utf8.empty()) return {};

	int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
	if (wlen <= 0) return utf8;

	std::wstring wstr(wlen, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &wstr[0], wlen);

	int alen = WideCharToMultiByte(1252, 0, wstr.data(), wlen, nullptr, 0, nullptr, nullptr);
	if (alen <= 0) return utf8;

	std::string out(alen, '\0');
	WideCharToMultiByte(1252, 0, wstr.data(), wlen, &out[0], alen, nullptr, nullptr);
	return out;
}

static bool ResolveFormString(
	const std::string& formStr,
	const std::unordered_map<std::string, UInt8>& modIndexMap,
	UInt8 fallbackModIdx,
	UInt32& outFormID)
{
	if (formStr.empty()) return false;

	if (formStr[0] == '@')
	{
		size_t colonPos = formStr.find(':');
		if (colonPos == std::string::npos || colonPos <= 1 || colonPos + 1 >= formStr.size())
			return false;

		std::string modName = ToLowerStr(formStr.substr(1, colonPos - 1));
		auto it = modIndexMap.find(modName);
		if (it == modIndexMap.end())
			return false;

		std::string hexPart = formStr.substr(colonPos + 1);
		char* endPtr = nullptr;
		unsigned long rawId = std::strtoul(hexPart.c_str(), &endPtr, 16);
		if (endPtr == hexPart.c_str())
			return false;

		outFormID = (static_cast<UInt32>(it->second) << 24) | (static_cast<UInt32>(rawId) & 0x00FFFFFF);
		return true;
	}

	char* endPtr = nullptr;
	unsigned long rawId = std::strtoul(formStr.c_str(), &endPtr, 16);
	if (endPtr == formStr.c_str())
		return false;

	UInt32 val = static_cast<UInt32>(rawId);
	if ((val & 0xFF000000) == 0)
		outFormID = (static_cast<UInt32>(fallbackModIdx) << 24) | (val & 0x00FFFFFF);
	else
		outFormID = val;

	return true;
}

static void ExtractResponsesFromObject(const nlohmann::json& obj, std::vector<std::string>& outResponses)
{
	const nlohmann::json* respField = nullptr;
	if (obj.contains("RESP"))
		respField = &obj["RESP"];
	else if (obj.contains("NAM1"))
		respField = &obj["NAM1"];

	if (!respField) return;

	if (respField->is_array())
	{
		for (const auto& item : *respField)
		{
			if (item.is_string())
				outResponses.push_back(Utf8ToWin1252(item.get<std::string>()));
		}
	}
	else if (respField->is_object())
	{
		std::vector<std::pair<int, std::string>> indexed;
		for (auto it = respField->begin(); it != respField->end(); ++it)
		{
			if (it.value().is_string())
				indexed.emplace_back(std::atoi(it.key().c_str()), Utf8ToWin1252(it.value().get<std::string>()));
		}
		std::sort(indexed.begin(), indexed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		for (auto& kv : indexed)
			outResponses.push_back(std::move(kv.second));
	}
	else if (respField->is_string())
	{
		std::string s = Utf8ToWin1252(respField->get<std::string>());
		if (!s.empty())
			outResponses.push_back(std::move(s));
	}
}

// ============================================================================
// CARREGAMENTO DE JSONs (.info.json, .lscr.json E .mesg.json)
// ============================================================================

static void LoadAllStringJsons()
{
#if RUNTIME
	DataHandler* dh = DataHandler::Get();
	if (!dh)
	{
		_ERROR("[NVSD] DataHandler::Get() retornou nullptr!");
		return;
	}

	std::unordered_map<std::string, UInt8> modIndexMap;
	UInt8 modCount = dh->GetActiveModCount();
	for (UInt8 i = 0; i < modCount; ++i)
	{
		const char* modName = dh->GetNthModName(i);
		if (modName && modName[0])
			modIndexMap[ToLowerStr(modName)] = i;
	}

	enum class JsonKind { Info, Lscr, Mesg };

	struct StringFileJob
	{
		UInt8 modIndex;
		std::string fileName;
		JsonKind kind;
	};
	std::vector<StringFileJob> jobs;

	WIN32_FIND_DATAA fd{};
	HANDLE hFind = FindFirstFileA("Data\\strings\\*.json", &fd);
	if (hFind != INVALID_HANDLE_VALUE)
	{
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;

			std::string fname = fd.cFileName;
			std::string fnameLower = ToLowerStr(fname);

			const std::string infoSuffix = ".info.json";
			const std::string lscrSuffix = ".lscr.json";
			const std::string mesgSuffix = ".mesg.json";

			JsonKind kind{};
			std::string pluginLower;

			if (fnameLower.size() > infoSuffix.size() &&
				fnameLower.compare(fnameLower.size() - infoSuffix.size(), infoSuffix.size(), infoSuffix) == 0)
			{
				kind = JsonKind::Info;
				pluginLower = fnameLower.substr(0, fnameLower.size() - infoSuffix.size());
			}
			else if (fnameLower.size() > lscrSuffix.size() &&
				fnameLower.compare(fnameLower.size() - lscrSuffix.size(), lscrSuffix.size(), lscrSuffix) == 0)
			{
				kind = JsonKind::Lscr;
				pluginLower = fnameLower.substr(0, fnameLower.size() - lscrSuffix.size());
			}
			else if (fnameLower.size() > mesgSuffix.size() &&
				fnameLower.compare(fnameLower.size() - mesgSuffix.size(), mesgSuffix.size(), mesgSuffix) == 0)
			{
				kind = JsonKind::Mesg;
				pluginLower = fnameLower.substr(0, fnameLower.size() - mesgSuffix.size());
			}
			else
			{
				continue;
			}

			auto it = modIndexMap.find(pluginLower);
			if (it != modIndexMap.end())
				jobs.push_back({ it->second, fname, kind });

		} while (FindNextFileA(hFind, &fd));
		FindClose(hFind);
	}

	std::sort(jobs.begin(), jobs.end(), [](const StringFileJob& a, const StringFileJob& b) {
		return a.modIndex < b.modIndex;
		});

	g_infoResponses.clear();
	g_infoResponses.reserve(80000);

	g_infoPrompts.clear();
	g_infoPrompts.reserve(4096);

	g_lscrDescriptions.clear();
	g_lscrDescriptions.reserve(2048);

	g_messageButtons.clear();
	g_messageButtons.reserve(2048);

	size_t infoFilesLoaded = 0;
	size_t infoEntriesTotal = 0;
	size_t infoPromptsTotal = 0;
	size_t lscrFilesLoaded = 0;
	size_t lscrEntriesTotal = 0;
	size_t mesgFilesLoaded = 0;
	size_t mesgEntriesTotal = 0;

	for (const auto& job : jobs)
	{
		std::string fullPath = "Data\\strings\\" + job.fileName;
		std::ifstream ifs(fullPath);
		if (!ifs.is_open())
		{
			_ERROR("[NVSD] Falha ao abrir: %s", fullPath.c_str());
			continue;
		}

		try
		{
			nlohmann::json root = nlohmann::json::parse(ifs);

			if (job.kind == JsonKind::Info)
			{
				const nlohmann::json* listNode = nullptr;
				if (root.is_array())
					listNode = &root;
				else if (root.is_object() && root.contains("INFO"))
					listNode = &root["INFO"];
				else if (root.is_object() && root.contains("info"))
					listNode = &root["info"];
				else if (root.is_object())
					listNode = &root;

				if (!listNode) continue;

				size_t fileCount = 0;
				size_t filePromptCount = 0;
				auto processInfoObj = [&](const nlohmann::json& obj)
					{
						if (!obj.is_object() || !obj.contains("FORM") || !obj["FORM"].is_string())
							return;

						UInt32 resolvedFormID = 0;
						if (!ResolveFormString(obj["FORM"].get<std::string>(), modIndexMap, job.modIndex, resolvedFormID))
							return;

						if (obj.contains("RNAM") && obj["RNAM"].is_string())
						{
							std::string prompt = Utf8ToWin1252(obj["RNAM"].get<std::string>());
							if (!prompt.empty())
							{
								g_infoPrompts[resolvedFormID] = std::move(prompt);
								++filePromptCount;
							}
						}

						std::vector<std::string> resps;
						ExtractResponsesFromObject(obj, resps);
						if (!resps.empty())
						{
							g_infoResponses[resolvedFormID] = std::move(resps);
							++fileCount;
						}
					};

				if (listNode->is_array())
				{
					for (const auto& entry : *listNode)
						processInfoObj(entry);
				}
				else if (listNode->is_object())
				{
					for (auto it = listNode->begin(); it != listNode->end(); ++it)
						processInfoObj(it.value());
				}

				infoEntriesTotal += fileCount;
				infoPromptsTotal += filePromptCount;
				++infoFilesLoaded;
				_MESSAGE("[NVSD] [INFO] %s (modIdx=%u) -> %zu falas lidas, %zu prompts RNAM",
					job.fileName.c_str(), job.modIndex, fileCount, filePromptCount);
			}
			else if (job.kind == JsonKind::Lscr)
			{
				const nlohmann::json* listNode = nullptr;
				if (root.is_array())
					listNode = &root;
				else if (root.is_object() && root.contains("LSCR"))
					listNode = &root["LSCR"];
				else if (root.is_object() && root.contains("lscr"))
					listNode = &root["lscr"];
				else if (root.is_object())
					listNode = &root;

				if (!listNode) continue;

				size_t fileCount = 0;
				auto processLscrObj = [&](const nlohmann::json& obj)
					{
						if (!obj.is_object() || !obj.contains("FORM") || !obj["FORM"].is_string())
							return;
						if (!obj.contains("DESC") || !obj["DESC"].is_string())
							return;

						UInt32 resolvedFormID = 0;
						if (!ResolveFormString(obj["FORM"].get<std::string>(), modIndexMap, job.modIndex, resolvedFormID))
							return;

						std::string desc = Utf8ToWin1252(obj["DESC"].get<std::string>());
						if (!desc.empty())
						{
							g_lscrDescriptions[resolvedFormID] = std::move(desc);
							++fileCount;
						}
					};

				if (listNode->is_array())
				{
					for (const auto& entry : *listNode)
						processLscrObj(entry);
				}
				else if (listNode->is_object())
				{
					for (auto it = listNode->begin(); it != listNode->end(); ++it)
						processLscrObj(it.value());
				}

				lscrEntriesTotal += fileCount;
				++lscrFilesLoaded;
				_MESSAGE("[NVSD] [LSCR] %s (modIdx=%u) -> %zu loadscreens lidas", job.fileName.c_str(), job.modIndex, fileCount);
			}
			else // JsonKind::Mesg
			{
				const nlohmann::json* listNode = nullptr;
				if (root.is_array())
					listNode = &root;
				else if (root.is_object() && root.contains("MESG"))
					listNode = &root["MESG"];
				else if (root.is_object() && root.contains("mesg"))
					listNode = &root["mesg"];
				else if (root.is_object())
					listNode = &root;

				if (!listNode) continue;

				size_t fileCount = 0;
				auto processMesgObj = [&](const nlohmann::json& obj)
					{
						if (!obj.is_object() || !obj.contains("FORM") || !obj["FORM"].is_string())
							return;
						if (!obj.contains("ITXT"))
							return;

						UInt32 resolvedFormID = 0;
						if (!ResolveFormString(obj["FORM"].get<std::string>(), modIndexMap, job.modIndex, resolvedFormID))
							return;

						std::vector<std::string> buttons;
						const auto& itxt = obj["ITXT"];
						if (itxt.is_array())
						{
							for (const auto& item : itxt)
							{
								if (item.is_string())
								{
									std::string text = Utf8ToWin1252(item.get<std::string>());
									if (!text.empty())
										buttons.push_back(std::move(text));
								}
							}
						}
						else if (itxt.is_string())
						{
							std::string text = Utf8ToWin1252(itxt.get<std::string>());
							if (!text.empty())
								buttons.push_back(std::move(text));
						}

						if (!buttons.empty())
						{
							g_messageButtons[resolvedFormID] = std::move(buttons);
							++fileCount;
						}
					};

				if (listNode->is_array())
				{
					for (const auto& entry : *listNode)
						processMesgObj(entry);
				}
				else if (listNode->is_object())
				{
					for (auto it = listNode->begin(); it != listNode->end(); ++it)
						processMesgObj(it.value());
				}

				mesgEntriesTotal += fileCount;
				++mesgFilesLoaded;
				_MESSAGE("[NVSD] [MESG] %s (modIdx=%u) -> %zu menus lidos", job.fileName.c_str(), job.modIndex, fileCount);
			}
		}
		catch (const std::exception& e)
		{
			_ERROR("[NVSD] Erro JSON em %s: %s", fullPath.c_str(), e.what());
		}
	}

	_MESSAGE("[NVSD] Total INFO: %zu arquivos, %zu registros unicos (entradas=%zu)",
		infoFilesLoaded, g_infoResponses.size(), infoEntriesTotal);
	_MESSAGE("[NVSD] Total RNAM: %zu prompts unicos", g_infoPrompts.size());
	_MESSAGE("[NVSD] Total LSCR: %zu arquivos, %zu registros unicos (entradas=%zu)",
		lscrFilesLoaded, g_lscrDescriptions.size(), lscrEntriesTotal);
	_MESSAGE("[NVSD] Total MESG: %zu arquivos, %zu menus unicos (entradas=%zu)",
		mesgFilesLoaded, g_messageButtons.size(), mesgEntriesTotal);
#endif
}

// ============================================================================
// APLICAÇÃO DOS PROMPTS RNAM (opções de diálogo)
// ============================================================================

static void ApplyInfoPrompts()
{
	size_t applied = 0;

	for (const auto& kv : g_infoPrompts)
	{
		TESForm* form = LookupFormByID(kv.first);
		if (form && form->typeID == kFormType_TESTopicInfo)
		{
			static_cast<TESTopicInfo*>(form)->prompt.Set(kv.second.c_str());
			++applied;
		}
		else
		{
			_ERROR("[NVSD] RNAM: form %08X nao resolvido (form=%p, tipo=%u)",
				kv.first, form, form ? form->typeID : 0);
		}
	}

	_MESSAGE("[NVSD] Prompts RNAM aplicados: %zu de %zu", applied, g_infoPrompts.size());
}

// ============================================================================
// APLICAÇÃO DOS BOTÕES ITXT (menus de MESG)
// ============================================================================

static void ApplyMessageButtons()
{
	size_t applied = 0;
	size_t appliedButtons = 0;

	for (const auto& kv : g_messageButtons)
	{
		TESForm* form = LookupFormByID(kv.first);
		if (form && form->typeID == kFormType_BGSMessage)
		{
			BGSMessage* message = static_cast<BGSMessage*>(form);
			size_t idx = 0;
			for (auto iter = message->buttons.Begin(); !iter.End() && idx < kv.second.size(); ++iter, ++idx)
			{
				iter->buttonText.Set(kv.second[idx].c_str());
				++appliedButtons;
			}
			++applied;
		}
		else
		{
			_ERROR("[NVSD] MESG: form %08X nao resolvido (form=%p, tipo=%u)",
				kv.first, form, form ? form->typeID : 0);
		}
	}

	_MESSAGE("[NVSD] Botoes ITXT aplicados: %zu de %zu menus (%zu botoes)",
		applied, g_messageButtons.size(), appliedButtons);
}

// ============================================================================
// HOOK EM 0x61E780 (TESTopicInfo::GetResponses)
// ============================================================================

struct TESTopicInfoResponse
{
	struct Data
	{
		UInt32	emotionType;	// 00
		UInt32	emotionValue;	// 04
		UInt32	unused;			// 08
		UInt8	responseNumber;	// 0C
		UInt8	pad00D[3];
		UInt32	sound;			// 10
		UInt8	flags;			// 14
		UInt8	pad015[3];
	};

	Data					data;
	String					responseText;
	void* speakerAnimation;
	void* listenerAnimation;
	TESTopicInfoResponse* next;
};

static UInt8 g_trampolineBuffer[16] = {};
typedef TESTopicInfoResponse** (__thiscall* _TESTopicInfo_GetResponses)(TESTopicInfo* thisPtr, void* arg1);
static _TESTopicInfo_GetResponses s_original_GetResponses = nullptr;

static TESTopicInfoResponse** __fastcall Hook_TESTopicInfo_GetResponses(TESTopicInfo* thisPtr, void* dummyEDX, void* arg1)
{
	TESTopicInfoResponse** responseList = s_original_GetResponses(thisPtr, arg1);

	if (thisPtr && responseList && *responseList)
	{
		auto it = g_infoResponses.find(thisPtr->refID);
		if (it != g_infoResponses.end())
		{
			const auto& translations = it->second;
			size_t idx = 0;
			for (TESTopicInfoResponse* iter = *responseList; iter != nullptr; iter = iter->next, ++idx)
			{
				if (idx < translations.size())
				{
					iter->responseText.Set(translations[idx].c_str());
				}
			}
		}
	}

	return responseList;
}

static void InstallTopicInfoHook()
{
	const uintptr_t targetFunc = 0x61E780;

	DWORD oldProtect = 0;
	if (!VirtualProtect(g_trampolineBuffer, sizeof(g_trampolineBuffer), PAGE_EXECUTE_READWRITE, &oldProtect))
	{
		_ERROR("[NVSD] Falha no VirtualProtect do trampoline buffer (INFO)!");
		return;
	}

	memcpy(g_trampolineBuffer, reinterpret_cast<const void*>(targetFunc), 5);

	g_trampolineBuffer[5] = 0xE9;
	uintptr_t returnAddr = targetFunc + 5;
	uintptr_t jumpFrom = reinterpret_cast<uintptr_t>(&g_trampolineBuffer[5]);
	*reinterpret_cast<int32_t*>(&g_trampolineBuffer[6]) = static_cast<int32_t>(returnAddr - (jumpFrom + 5));

	s_original_GetResponses = (_TESTopicInfo_GetResponses)(void*)g_trampolineBuffer;
	WriteRelJump(targetFunc, reinterpret_cast<uintptr_t>(Hook_TESTopicInfo_GetResponses));

	_MESSAGE("[NVSD] Hook de INFO instalado em 0x61E780 com sucesso!");
}

// ============================================================================
// HOOK EM TESDescription::Get (VMT Index 4)
// ============================================================================

typedef char* (__thiscall* _TESDescription_Get)(TESDescription* thisPtr, TESForm* overrideForm, UInt32 chunkID);
static _TESDescription_Get s_original_TESDescription_Get = nullptr;

static char* __fastcall Hook_TESDescription_Get(
	TESDescription* thisPtr,
	void* dummyEDX,
	TESForm* overrideForm,
	UInt32 chunkID)
{
	// 1. Tenta identificar se overrideForm foi passado e se é um TESLoadScreen
	if (overrideForm && overrideForm->typeID == kFormType_TESLoadScreen)
	{
		auto it = g_lscrDescriptions.find(overrideForm->refID);
		if (it != g_lscrDescriptions.end())
		{
			return const_cast<char*>(it->second.c_str());
		}
	}
	else if (thisPtr)
	{
		// 2. Se overrideForm for nullptr, o TESDescription fica a +0x24 dentro do TESLoadScreen
		TESLoadScreen* parentLscr = reinterpret_cast<TESLoadScreen*>(reinterpret_cast<uintptr_t>(thisPtr) - 0x24);
		if (parentLscr && parentLscr->typeID == kFormType_TESLoadScreen)
		{
			auto it = g_lscrDescriptions.find(parentLscr->refID);
			if (it != g_lscrDescriptions.end())
			{
				return const_cast<char*>(it->second.c_str());
			}
		}
	}

	// 3. Demais forms (Perks, Skills, etc.) chamam a leitura original do disco/ESM
	if (s_original_TESDescription_Get)
		return s_original_TESDescription_Get(thisPtr, overrideForm, chunkID);

	return const_cast<char*>("");
}

static void InstallLscrHook()
{
	TESDescription* sampleDesc = nullptr;

	// 1. Tenta encontrar a VMT através de qualquer LoadScreen que foi lida dos JSONs
	for (const auto& kv : g_lscrDescriptions)
	{
		TESForm* form = LookupFormByID(kv.first);
		if (form && form->typeID == kFormType_TESLoadScreen)
		{
			sampleDesc = &(static_cast<TESLoadScreen*>(form)->description);
			break;
		}
	}

	// 2. Fallback: FormIDs vanilla conhecidos de LoadScreen e Perk (FalloutNV.esm)
	if (!sampleDesc)
	{
		const UInt32 fallbackIDs[] = {
			0x0002B3CA, 0x0002AE47, 0x0002AE38, 0x00073851, 0x00014B97
		};
		for (UInt32 id : fallbackIDs)
		{
			TESForm* form = LookupFormByID(id);
			if (form)
			{
				if (form->typeID == kFormType_TESLoadScreen)
				{
					sampleDesc = &(static_cast<TESLoadScreen*>(form)->description);
					break;
				}
				else if (form->typeID == kFormType_BGSPerk)
				{
					sampleDesc = &(static_cast<BGSPerk*>(form)->description);
					break;
				}
			}
		}
	}

	if (!sampleDesc)
	{
		_ERROR("[NVSD] Nao foi possivel encontrar uma instancia de TESDescription para obter a VMT!");
		return;
	}

	void** vtbl = *reinterpret_cast<void***>(sampleDesc);
	if (!vtbl || !vtbl[4])
	{
		_ERROR("[NVSD] VMT de TESDescription invalida!");
		return;
	}

	DWORD oldProtect = 0;
	if (!VirtualProtect(&vtbl[4], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect))
	{
		_ERROR("[NVSD] Falha no VirtualProtect da VMT de TESDescription!");
		return;
	}

	s_original_TESDescription_Get = reinterpret_cast<_TESDescription_Get>(vtbl[4]);
	vtbl[4] = reinterpret_cast<void*>(Hook_TESDescription_Get);
	VirtualProtect(&vtbl[4], sizeof(void*), oldProtect, &oldProtect);

	_MESSAGE("[NVSD] Hook VMT de LSCR instalado em TESDescription::Get com sucesso! (vtbl=%p, original=%p)",
		vtbl, s_original_TESDescription_Get);
}

// ============================================================================
// CICLO DE VIDA DO PLUGIN NVSE
// ============================================================================

void MessageHandler(NVSEMessagingInterface::Message* msg)
{
	if (!msg) return;

	if (msg->type == NVSEMessagingInterface::kMessage_DeferredInit)
	{
		LoadAllStringJsons();
		ApplyInfoPrompts();
		ApplyMessageButtons();
		InstallTopicInfoHook();
		InstallLscrHook();
	}
}

bool NVSEPlugin_Query(const NVSEInterface* nvse, PluginInfo* info)
{
	info->infoVersion = PluginInfo::kInfoVersion;
	info->name = "NVSD_Native";
	info->version = 1;

	if (nvse->nvseVersion < PACKED_NVSE_VERSION)
	{
		_ERROR("NVSE version too old (got %08X expected at least %08X)", nvse->nvseVersion, PACKED_NVSE_VERSION);
		return false;
	}

	if (nvse->isEditor)
		return false;

	if (nvse->runtimeVersion < RUNTIME_VERSION_1_4_0_525)
	{
		_ERROR("incorrect runtime version (got %08X need at least %08X)", nvse->runtimeVersion, RUNTIME_VERSION_1_4_0_525);
		return false;
	}

	if (nvse->isNogore)
	{
		_ERROR("NoGore is not supported");
		return false;
	}

	return true;
}

bool NVSEPlugin_Load(NVSEInterface* nvse)
{
	g_pluginHandle = nvse->GetPluginHandle();
	g_nvseInterface = nvse;

	g_messagingInterface = static_cast<NVSEMessagingInterface*>(nvse->QueryInterface(kInterface_Messaging));
	if (g_messagingInterface)
		g_messagingInterface->RegisterListener(g_pluginHandle, "NVSE", MessageHandler);

	return true;
}