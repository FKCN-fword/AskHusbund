// ODragonSeedNative - answers "where is my husband?" natively.
//
// Why: the old flow was  Papyrus script -> global variable -> dialogue condition. The script is asynchronous, so the
// dialogue could pick its answer before the script had written the globals (stale / random answers).
// This plugin computes the answer in C++ when the dialogue menu opens (and again, synchronously, when the Papyrus
// function ODragonSeedNative.Refresh is called), and writes the two globals used by ODragonSeed.esp:
//   DBOEHusbandState  (ODragonSeed.esp 0x8A4): 0 = alive, location unknown, 1 = alive, location known, 2 = dead
//   DBOEHusbandLocIdx (ODragonSeed.esp 0x815): 1-based number of the answer line (position in DBOELocIndex.json)
//
// Spouse pairs are read straight from the loaded RELA (relationship) records. DBOESpouses.json / DBOESpousesManual.json
// are only used as a fallback / manual override.

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unordered_map>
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

	struct RefEntry
	{
		RE::FormID  local;
		std::string plugin;
	};

	struct Result
	{
		int           state{ 0 };
		std::uint32_t idx{ 0 };
		std::string   why;
	};

	std::unordered_map<RE::FormID, RE::FormID>              g_spouse;  // NPC_ base -> spouse NPC_ base
	std::unordered_map<RE::FormID, std::vector<RefEntry>>   g_refs;    // NPC_ base -> placed references
	std::unordered_map<RE::FormID, std::uint32_t>           g_locIdx;  // BGSLocation -> answer line number
	int                                                     g_noRecordState = 2;  // ring but no spouse record: 2 = widow (original behaviour), 0 = "far away"
	bool                                                    g_ready = false;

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
			}
		}
	}

	// Spouse pairs from the loaded RELA records. The "Spouse" association type is found by looking at the relationship
	// between Alvor and Sigrid (Skyrim.esm 0x13475 / 0x13476), who are married in the base game.
	void LoadSpousesFromGame()
	{
		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh) {
			return;
		}
		auto* alvorForm = Lookup(0x13475, "Skyrim.esm");
		auto* sigridForm = Lookup(0x13476, "Skyrim.esm");
		auto* alvor = alvorForm ? alvorForm->As<RE::TESNPC>() : nullptr;
		auto* sigrid = sigridForm ? sigridForm->As<RE::TESNPC>() : nullptr;

		auto& rels = dh->GetFormArray<RE::BGSRelationship>();
		logger::info("RELA records loaded: {}", rels.size());

		RE::BGSAssociationType* spouseType = nullptr;
		if (alvor && sigrid) {
			for (auto* r : rels) {
				if (!r || !r->npc1 || !r->npc2) {
					continue;
				}
				if ((r->npc1 == alvor && r->npc2 == sigrid) || (r->npc1 == sigrid && r->npc2 == alvor)) {
					spouseType = r->assocType;
					break;
				}
			}
		}
		if (!spouseType) {
			logger::warn("could not identify the Spouse association type (Alvor/Sigrid not found); using JSON pairs only");
			return;
		}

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

	// Pair files: [ {"a":"0x00013475","ap":"Skyrim.esm","b":"0x00013476","bp":"Skyrim.esm"}, ... ]
	void LoadPairsJson(const std::string& a_name, bool a_override)
	{
		const auto j = LoadJson(a_name);
		if (!j.is_array()) {
			return;
		}
		std::size_t count = 0;
		for (const auto& e : j) {
			try {
				RE::FormID la = 0, lb = 0;
				if (!ParseHex(e.at("a"), la) || !ParseHex(e.at("b"), lb)) {
					continue;
				}
				auto* fa = Lookup(la, e.value("ap", ""s));
				auto* fb = Lookup(lb, e.value("bp", ""s));
				if (!fa || !fb) {
					continue;
				}
				if (a_override) {
					g_spouse[fa->formID] = fb->formID;
					g_spouse[fb->formID] = fa->formID;
				} else {
					g_spouse.emplace(fa->formID, fb->formID);
					g_spouse.emplace(fb->formID, fa->formID);
				}
				++count;
			} catch (...) {
			}
		}
		logger::info("{}: {} pairs", a_name, count);
	}

	// Placed references: [ {"b":"0x00003A16","bp":"BSHeartland.esm","r":"0x00003A46","rp":"BSHeartland.esm"}, ... ]
	void LoadRefsJson(const std::string& a_name)
	{
		const auto j = LoadJson(a_name);
		if (!j.is_array()) {
			return;
		}
		std::size_t count = 0;
		for (const auto& e : j) {
			try {
				RE::FormID lb = 0, lr = 0;
				if (!ParseHex(e.at("b"), lb) || !ParseHex(e.at("r"), lr)) {
					continue;
				}
				auto* base = Lookup(lb, e.value("bp", ""s));
				if (!base) {
					continue;
				}
				g_refs[base->formID].push_back({ lr, e.value("rp", ""s) });
				++count;
			} catch (...) {
			}
		}
		logger::info("{}: {} references", a_name, count);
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

	Result Evaluate(RE::TESNPC* a_wife)
	{
		Result res;
		const auto it = g_spouse.find(a_wife->formID);
		if (it == g_spouse.end()) {
			res.state = g_noRecordState;
			res.why = "no spouse record";
			return res;
		}

		const auto  husbandID = it->second;
		RE::Actor*  living = nullptr;
		bool        anyDead = false;
		std::size_t resolved = 0;

		const auto rit = g_refs.find(husbandID);
		if (rit != g_refs.end()) {
			for (const auto& e : rit->second) {
				auto* form = Lookup(e.local, e.plugin);
				auto* actor = form ? form->As<RE::Actor>() : nullptr;
				if (!actor) {
					continue;
				}
				++resolved;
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
		}

		if (!living) {
			if (anyDead) {
				res.state = 2;
				res.why = "husband reference is dead";
			} else {
				res.state = 0;
				res.why = resolved ? "husband reference disabled" : "husband reference not resolved";
			}
			return res;
		}

		res.state = 0;
		res.why = "alive, location not listed";
		auto* loc = living->GetCurrentLocation();
		int   guard = 0;
		for (auto* l = loc; l && guard < 16; l = l->parentLoc, ++guard) {
			const auto f = g_locIdx.find(l->formID);
			if (f != g_locIdx.end()) {
				res.state = 1;
				res.idx = f->second;
				res.why = guard == 0 ? "alive, location found" : "alive, parent location found";
				break;
			}
		}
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

	bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm)
	{
		a_vm->RegisterFunction("Refresh", "ODragonSeedNative", PapyrusRefresh);
		return true;
	}

	void OnDataLoaded()
	{
		LoadIni();
		LoadSpousesFromGame();
		LoadPairsJson("DBOESpouses.json", false);       // fills gaps only
		LoadPairsJson("DBOESpousesManual.json", true);  // manual overrides
		LoadRefsJson("DBOESpouseRefs.json");
		LoadRefsJson("DBOEDeadRefs.json");
		LoadLocIndex();
		logger::info("spouse map: {} NPCs, reference map: {} NPCs, locations: {}", g_spouse.size(), g_refs.size(), g_locIdx.size());

		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(DialogueSink::GetSingleton());
		}
		g_ready = true;
		logger::info("ready");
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
