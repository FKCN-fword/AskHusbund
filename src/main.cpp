// ODragonSeedNative - answers "where is my husband?" natively.
//
// Why: the old flow was  Papyrus script -> global variable -> dialogue condition. The script is asynchronous, so the
// dialogue could pick its answer before the script had written the globals (stale / random answers).
// This plugin computes the answer in C++ when the dialogue menu opens (and again, synchronously, when the Papyrus
// function ODragonSeedNative.Refresh is called), and writes the two globals used by ODragonSeed.esp:
//   DBOEHusbandState  (ODragonSeed.esp 0x8A4): 0 = alive, location unknown, 1 = alive, location known, 2 = dead
//   DBOEHusbandLocIdx (ODragonSeed.esp 0x815): 1-based number of the answer line (position in DBOELocIndex.json)
//
// Spouse pairs are read straight from the loaded RELA (relationship) records and the husband's reference is searched
// in the game's own form table, so no generated JSON about spouses or references is used.
// The only data file still needed is DBOELocIndex.json: the answer lines in ODragonSeed.esp are numbered by its order.

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace std::literals;
namespace logger = SKSE::log;
using json = nlohmann::json;

SKSEPluginInfo(
	.Version = { 1, 0, 0, 0 },
	.Name = "ODragonSeedNative"sv,
	.Author = "GDML"sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary);

namespace
{
	constexpr auto kDir = "Data/SKSE/Plugins/ODragonSeed/"sv;
	constexpr auto kIni = "Data/SKSE/Plugins/ODragonSeedNative.ini"sv;
	constexpr auto kPlugin = "ODragonSeed.esp"sv;
	constexpr RE::FormID kStateLocal = 0x8A4;  // DBOEHusbandState
	constexpr RE::FormID kIdxLocal = 0x815;    // DBOEHusbandLocIdx

	struct Result
	{
		int           state{ 0 };
		std::uint32_t idx{ 0 };
		std::string   why;
	};

	std::unordered_map<RE::FormID, RE::FormID>              g_spouse;  // NPC_ base -> spouse NPC_ base
	std::unordered_map<RE::FormID, std::uint32_t>           g_locIdx;  // BGSLocation -> answer line number
	int                                                     g_noRecordState = 2;  // ring but no spouse record: 2 = widow (original behaviour), 0 = "far away"
	bool                                                    g_spouseOk = false;   // Spouse association type identified
	bool g_ready = false;
	bool g_logOn = true;  // Log=1/0 in the ini; the MCM toggle calls SetLogEnabled

	// One row of the MCM couple list: the wife (female NPC with a spouse record) and her husband.
	struct Couple
	{
		RE::FormID  wife{ 0 };
		RE::FormID  husband{ 0 };
		std::string wifeName;
		std::string husbandName;
	};
	std::vector<Couple>            g_couples;
	std::unordered_set<RE::FormID> g_wives;  // NPC_ base IDs of all wives in g_couples

	void SetupLog()
	{
		auto path = logger::log_directory();
		if (!path) {
			return;
		}
		*path /= "ODragonSeedNative.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
		auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
		spdlog::set_default_logger(std::move(log));
		spdlog::set_level(spdlog::level::info);
		spdlog::flush_on(spdlog::level::info);
	}

	void ApplyLogLevel()
	{
		spdlog::set_level(g_logOn ? spdlog::level::info : spdlog::level::off);
	}

	RE::TESForm* Lookup(RE::FormID a_local, const std::string& a_plugin)
	{
		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh) {
			return nullptr;
		}
		return dh->LookupForm(a_local, a_plugin);
	}

	bool ParseHex(const json& a_value, RE::FormID& a_out)
	{
		if (!a_value.is_string()) {
			return false;
		}
		try {
			a_out = static_cast<RE::FormID>(std::stoul(a_value.get<std::string>(), nullptr, 16));
			return true;
		} catch (...) {
			return false;
		}
	}

	json LoadJson(const std::string& a_name)
	{
		std::ifstream file(std::string(kDir) + a_name);
		if (!file.is_open()) {
			logger::warn("cannot open {}", a_name);
			return json();
		}
		auto j = json::parse(file, nullptr, false);
		if (j.is_discarded()) {
			logger::warn("invalid json {}", a_name);
			return json();
		}
		return j;
	}

	void LoadIni()
	{
		std::ifstream file{ std::string(kIni) };
		if (!file.is_open()) {
			return;
		}
		std::string line;
		while (std::getline(file, line)) {
			const auto pos = line.find('=');
			if (pos == std::string::npos) {
				continue;
			}
			auto key = line.substr(0, pos);
			auto val = line.substr(pos + 1);
			key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) { return std::isspace(c) != 0; }), key.end());
			if (key == "NoRecordState") {
					g_noRecordState = std::atoi(val.c_str());
				} else if (key == "Log") {
					g_logOn = std::atoi(val.c_str()) != 0;
				}
		}
	}

	// Spouse pairs from the loaded RELA records. The "Spouse" association type is found from the relationship between two
	// couples of the base game: Alvor/Sigrid (Skyrim.esm 0x13475/0x13476) and Nazeem/Ahlam (0x13BBF/0x13BBE).
	void LoadSpousesFromGame()
	{
		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh) {
			return;
		}
		auto asNpc = [](RE::FormID a_local) -> RE::TESNPC* {
			auto* f = Lookup(a_local, "Skyrim.esm");
			return f ? f->As<RE::TESNPC>() : nullptr;
		};
		RE::TESNPC* couples[2][2] = { { asNpc(0x13475), asNpc(0x13476) }, { asNpc(0x13BBF), asNpc(0x13BBE) } };

		auto& rels = dh->GetFormArray<RE::BGSRelationship>();
		logger::info("RELA records loaded: {}", rels.size());

		RE::BGSAssociationType* spouseType = nullptr;
		for (auto& c : couples) {
			if (!c[0] || !c[1]) {
				continue;
			}
			for (auto* r : rels) {
				if (!r || !r->npc1 || !r->npc2) {
					continue;
				}
				if ((r->npc1 == c[0] && r->npc2 == c[1]) || (r->npc1 == c[1] && r->npc2 == c[0])) {
					spouseType = r->assocType;
					break;
				}
			}
			if (spouseType) {
				break;
			}
		}
		if (!spouseType) {
			logger::error("could not identify the Spouse association type; every wife will answer 'far away'");
			return;
		}
		g_spouseOk = true;

		std::size_t count = 0;
		for (auto* r : rels) {
			if (!r || r->assocType != spouseType || !r->npc1 || !r->npc2 || r->IsDeleted()) {
				continue;
			}
			const auto a = r->npc1->formID;
			const auto b = r->npc2->formID;
			g_spouse.emplace(a, b);
			g_spouse.emplace(b, a);
			++count;
		}
		logger::info("spouse relationships read from the game: {}", count);
	}

	// Couple list for the MCM: every NPC_ that has a spouse record and is female is a "wife"; her spouse is the "husband".
	// Same one-spouse-per-NPC rule as g_spouse (first record wins), so the list matches what the dialogue uses.
	void BuildCouples()
	{
		g_couples.clear();
		g_wives.clear();
		for (const auto& [a, b] : g_spouse) {
			auto* wife = RE::TESForm::LookupByID<RE::TESNPC>(a);
			auto* husband = RE::TESForm::LookupByID<RE::TESNPC>(b);
			if (!wife || !husband || wife->GetSex() != RE::SEX::kFemale) {
				continue;
			}
			const char* wn = wife->GetName();
			if (!wn || !*wn) {
				continue;
			}
			const char* hn = husband->GetName();
			Couple c;
			c.wife = a;
			c.husband = b;
			c.wifeName = wn;
			c.husbandName = (hn && *hn) ? hn : "-";
			g_couples.push_back(std::move(c));
			g_wives.insert(a);
		}
		std::sort(g_couples.begin(), g_couples.end(), [](const Couple& l, const Couple& r) {
			return l.wifeName != r.wifeName ? l.wifeName < r.wifeName : l.wife < r.wife;
		});
		logger::info("couple list for the MCM: {} wives", g_couples.size());
	}

	// All loaded references whose base is the given NPC_ (searched in the game's form table).
	std::vector<RE::Actor*> FindRefs(RE::FormID a_baseID)
	{
		std::vector<RE::Actor*> actors;
		{
			const auto& [map, lock] = RE::TESForm::GetAllForms();
			if (!map) {
				return actors;
			}
			[[maybe_unused]] const RE::BSReadWriteLock l{ lock };
			for (auto& [id, form] : *map) {
				if (form && form->GetFormType() == RE::FormType::ActorCharacter) {
					if (auto* actor = form->As<RE::Actor>()) {
						actors.push_back(actor);
					}
				}
			}
		}  // lock released before touching the actors

		std::vector<RE::Actor*> out;
		for (auto* actor : actors) {
			auto* base = actor->GetActorBase();
			if (base && base->formID == a_baseID) {
				out.push_back(actor);
			}
		}
		return out;
	}

	// Location list: [ {"l":14988,"lp":"BSHeartland.esm"}, ... ]  (position + 1 = answer line number)
	void LoadLocIndex()
	{
		const auto j = LoadJson("DBOELocIndex.json");
		if (!j.is_array()) {
			return;
		}
		std::uint32_t i = 0;
		for (const auto& e : j) {
			++i;
			try {
				if (!e.at("l").is_number_integer()) {
					continue;
				}
				auto* form = Lookup(static_cast<RE::FormID>(e.at("l").get<std::uint32_t>()), e.value("lp", ""s));
				if (form) {
					g_locIdx.emplace(form->formID, i);
				}
			} catch (...) {
			}
		}
		logger::info("DBOELocIndex.json: {} of {} locations resolved", g_locIdx.size(), j.size());
	}

	// Location the husband's current AI package points at. Only the "near reference" package location type is used
	// (resolved through the reference's own current location); other types (cell, editor location, alias ...) are ignored.
	RE::BGSLocation* LocationFromPackage(RE::Actor* a_actor, std::string& a_info)
	{
		auto* package = a_actor->GetCurrentPackage();
		if (!package) {
			a_info = "none";
			return nullptr;
		}
		a_info = std::format("{:08X}", package->formID);
		auto* packLoc = package->packLoc;
		if (!packLoc) {
			a_info += "/noloc";
			return nullptr;
		}
		const auto type = packLoc->locType.underlying();
		a_info += std::format("/type{}", type);
		if (packLoc->locType.get() == RE::PackageLocation::Type::kNearReference) {
			auto ref = packLoc->data.refHandle.get();
			if (ref) {
				return ref->GetCurrentLocation();
			}
		}
		return nullptr;
	}

	// First location of a_loc's parent chain that is in DBOELocIndex.json. Returns the line number (0 = none).
	std::uint32_t FindIndex(RE::BGSLocation* a_loc, int& a_depth)
	{
		a_depth = 0;
		for (auto* l = a_loc; l && a_depth < 16; l = l->parentLoc, ++a_depth) {
			const auto f = g_locIdx.find(l->formID);
			if (f != g_locIdx.end()) {
				return f->second;
			}
		}
		return 0;
	}

	Result Evaluate(RE::TESNPC* a_wife)
	{
		Result res;
		const auto it = g_spouse.find(a_wife->formID);
		if (it == g_spouse.end()) {
			res.state = g_spouseOk ? g_noRecordState : 0;
			res.why = g_spouseOk ? "no spouse record" : "spouse data unavailable";
			return res;
		}

		const auto  husbandID = it->second;
		RE::Actor*  living = nullptr;
		bool        anyDead = false;
		const auto  refs = FindRefs(husbandID);
		for (auto* actor : refs) {
			if (actor->IsDead()) {
				anyDead = true;
				continue;
			}
			if (actor->IsDisabled()) {
				continue;
			}
			if (!living) {
				living = actor;
			}
		}

		if (!living) {
			if (anyDead) {
				res.state = 2;
				res.why = "husband reference is dead";
			} else {
				res.state = 0;
				res.why = refs.empty() ? "husband reference not found" : "husband reference disabled";
			}
			return res;
		}

		res.state = 0;
		res.why = "alive, location not listed";

		// Source order: a loaded husband -> his real current location first; a husband who is not loaded -> the location
		// his current AI package points at first. The other one is the fallback. Both are written to the log.
		const bool       loaded = living->Is3DLoaded();
		auto*            current = living->GetCurrentLocation();
		std::string      pkgInfo;
		auto*            pkg = LocationFromPackage(living, pkgInfo);
		RE::BGSLocation* first = loaded ? current : (pkg ? pkg : current);
		RE::BGSLocation* second = (first == current) ? pkg : current;
		const char*      firstName = (first == current) ? "current" : "package";

		int           depth = 0;
		std::uint32_t idx = FindIndex(first, depth);
		const char*   used = firstName;
		if (!idx && second) {
			idx = FindIndex(second, depth);
			used = (first == current) ? "package" : "current";
		}
		if (idx) {
			res.state = 1;
			res.idx = idx;
			res.why = std::format("alive, location found via {}{}", used, depth ? " (parent)" : "");
		}
		res.why += std::format(" [loaded={} current={:08X} '{}' package={} loc={:08X} '{}']",
			loaded ? 1 : 0,
			current ? current->formID : 0u, current ? current->GetName() : "",
			pkgInfo,
			pkg ? pkg->formID : 0u, pkg ? pkg->GetName() : "");
		return res;
	}

	void Apply(const Result& a_res)
	{
		auto* idxGlobal = Lookup(kIdxLocal, std::string(kPlugin));
		auto* stateGlobal = Lookup(kStateLocal, std::string(kPlugin));
		auto* idx = idxGlobal ? idxGlobal->As<RE::TESGlobal>() : nullptr;
		auto* state = stateGlobal ? stateGlobal->As<RE::TESGlobal>() : nullptr;
		if (!idx || !state) {
			logger::warn("ODragonSeed.esp globals not found");
			return;
		}
		idx->value = static_cast<float>(a_res.idx);
		state->value = static_cast<float>(a_res.state);
	}

	void Refresh(RE::Actor* a_speaker, const char* a_source)
	{
		if (!g_ready || !a_speaker) {
			return;
		}
		auto* wife = a_speaker->GetActorBase();
		if (!wife) {
			return;
		}
		const auto res = Evaluate(wife);
		Apply(res);
		logger::info("[{}] speaker={:08X} '{}' state={} idx={} ({})", a_source, a_speaker->formID, wife->GetName(), res.state, res.idx, res.why);
	}

	class DialogueSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		static DialogueSink* GetSingleton()
		{
			static DialogueSink singleton;
			return &singleton;
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && a_event->opening && a_event->menuName == RE::DialogueMenu::MENU_NAME.data()) {
				if (auto* mtm = RE::MenuTopicManager::GetSingleton()) {
					auto ref = mtm->speaker.get();
					if (ref) {
						Refresh(ref->As<RE::Actor>(), "menu");
					}
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	// Papyrus: ODragonSeedNative.Refresh(Actor) - synchronous, called from the topic fragment as a second trigger.
	void PapyrusRefresh(RE::StaticFunctionTag*, RE::Actor* a_actor)
	{
		Refresh(a_actor, "papyrus");
	}

	// ---- Papyrus: couple list for the MCM and scene counting (indexes are 0-based) ----
	std::int32_t PapyrusGetCoupleCount(RE::StaticFunctionTag*)
	{
		return static_cast<std::int32_t>(g_couples.size());
	}

	RE::BSFixedString PapyrusGetWifeName(RE::StaticFunctionTag*, std::int32_t a_index)
	{
		if (a_index < 0 || static_cast<std::size_t>(a_index) >= g_couples.size()) {
			return RE::BSFixedString("");
		}
		return RE::BSFixedString(g_couples[static_cast<std::size_t>(a_index)].wifeName.c_str());
	}

	RE::BSFixedString PapyrusGetHusbandName(RE::StaticFunctionTag*, std::int32_t a_index)
	{
		if (a_index < 0 || static_cast<std::size_t>(a_index) >= g_couples.size()) {
			return RE::BSFixedString("");
		}
		return RE::BSFixedString(g_couples[static_cast<std::size_t>(a_index)].husbandName.c_str());
	}

	// Key of a wife's scene counter: "k" + base FormID in hex. The list and the actor give the same text.
	RE::BSFixedString PapyrusGetWifeKey(RE::StaticFunctionTag*, std::int32_t a_index)
	{
		if (a_index < 0 || static_cast<std::size_t>(a_index) >= g_couples.size()) {
			return RE::BSFixedString("");
		}
		const auto key = std::format("k{:08X}", g_couples[static_cast<std::size_t>(a_index)].wife);
		return RE::BSFixedString(key.c_str());
	}

	// "" when the actor is not a wife of the couple list.
	RE::BSFixedString PapyrusWifeKey(RE::StaticFunctionTag*, RE::Actor* a_actor)
	{
		if (!a_actor) {
			return RE::BSFixedString("");
		}
		auto* base = a_actor->GetActorBase();
		if (!base || g_wives.find(base->formID) == g_wives.end()) {
			return RE::BSFixedString("");
		}
		const auto key = std::format("k{:08X}", base->formID);
		return RE::BSFixedString(key.c_str());
	}

	void PapyrusSetLogEnabled(RE::StaticFunctionTag*, bool a_enabled)
	{
		g_logOn = a_enabled;
		ApplyLogLevel();
	}

	bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm)
	{
		a_vm->RegisterFunction("Refresh", "ODragonSeedNative", PapyrusRefresh);
		a_vm->RegisterFunction("GetCoupleCount", "ODragonSeedNative", PapyrusGetCoupleCount);
		a_vm->RegisterFunction("GetWifeName", "ODragonSeedNative", PapyrusGetWifeName);
		a_vm->RegisterFunction("GetHusbandName", "ODragonSeedNative", PapyrusGetHusbandName);
		a_vm->RegisterFunction("GetWifeKey", "ODragonSeedNative", PapyrusGetWifeKey);
		a_vm->RegisterFunction("WifeKey", "ODragonSeedNative", PapyrusWifeKey);
		a_vm->RegisterFunction("SetLogEnabled", "ODragonSeedNative", PapyrusSetLogEnabled);
		return true;
	}

	void OnDataLoaded()
	{
		LoadIni();
		LoadSpousesFromGame();
		LoadLocIndex();
		BuildCouples();
		logger::info("spouse map: {} NPCs, locations: {}", g_spouse.size(), g_locIdx.size());

		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(DialogueSink::GetSingleton());
		}
		g_ready = true;
		logger::info("ready");
		ApplyLogLevel();  // Log=0 in the ini: quiet from here on (the MCM toggle can change it later)
	}

	void MessageHandler(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg && a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			OnDataLoaded();
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SetupLog();
	logger::info("ODragonSeedNative 1.0.0 loading");

	SKSE::GetMessagingInterface()->RegisterListener(MessageHandler);
	SKSE::GetPapyrusInterface()->Register(RegisterPapyrus);
	return true;
}
