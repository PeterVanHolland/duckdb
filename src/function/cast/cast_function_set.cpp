#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/cast/cast_statistics.hpp"

#include "duckdb/main/settings.hpp"

#include "duckdb/common/pair.hpp"
#include "duckdb/common/types/type_map.hpp"
#include "duckdb/function/cast_rules.hpp"
#include "duckdb/planner/collation_binding.hpp"
#include "duckdb/main/config.hpp"

namespace duckdb {

BindCastInput::BindCastInput(CastFunctionSet &function_set, optional_ptr<BindCastInfo> info,
                             optional_ptr<ClientContext> context)
    : function_set(function_set), info(info), context(context) {
}

//! Orders the stabilities from the most to the least stable
static idx_t StabilityRank(FunctionStability stability) {
	switch (stability) {
	case FunctionStability::CONSISTENT:
		return 0;
	case FunctionStability::CONSISTENT_WITHIN_QUERY:
		return 1;
	case FunctionStability::VOLATILE:
		return 2;
	}
	throw InternalException("Unsupported FunctionStability");
}

//! A cast that applies other casts is as stable as the least stable of them
static FunctionStability LeastStable(FunctionStability left, FunctionStability right) {
	return StabilityRank(left) >= StabilityRank(right) ? left : right;
}

BoundCastInfo BindCastInput::GetCastFunction(const LogicalType &source, const LogicalType &target) {
	GetCastFunctionInput input(context);
	input.query_location = query_location;
	auto result = function_set.GetCastFunction(source, target, input);
	stability = LeastStable(stability, result.GetStability());
	return result;
}

BindCastFunction::BindCastFunction(bind_cast_function_t function_p, unique_ptr<BindCastInfo> info_p)
    : function(function_p), info(std::move(info_p)) {
}

struct MapCastNode {
	MapCastNode(BoundCastInfo info, int64_t implicit_cast_cost)
	    : cast_info(std::move(info)), bind_function(nullptr), implicit_cast_cost(implicit_cast_cost) {
	}
	MapCastNode(bind_cast_function_t func, int64_t implicit_cast_cost)
	    : cast_info(nullptr), bind_function(func), implicit_cast_cost(implicit_cast_cost) {
	}

	//! The two types of the cast, which the cast map refers to
	LogicalType source;
	LogicalType target;
	BoundCastInfo cast_info;
	bind_cast_function_t bind_function;
	int64_t implicit_cast_cost;
};

//! What extensions registered with a cast function set. It holds maps that refer to the casts and their types,
//! which the set owns, so that giving up a registry runs no other code
struct CastFunctionRegistry {
	explicit CastFunctionRegistry(vector<CombineTypesRule> combine_rules_p)
	    : combine_rules(std::move(combine_rules_p)) {
	}
	CastFunctionRegistry(const CastFunctionRegistry &other);

	//! Registered cast providers, searched newest-first before the built-in fallback
	vector<BindCastFunction> registered_bind_functions;
	//! The registered combine rules in front of the built-in ones
	vector<CombineTypesRule> combine_rules;
	//! If any custom cast functions have been defined using RegisterCastFunction, this holds the map
	optional_ptr<MapCastInfo> map_info;
};

CastFunctionSet::CastFunctionSet()
    : default_bind_function(DefaultCasts::GetDefaultCastFunction), combine_rules(DefaultCombineTypesRules()),
      published_registry(nullptr) {
}

CastFunctionSet::CastFunctionSet(DBConfig &config_p) : CastFunctionSet() {
	this->config = &config_p;
}

CastFunctionSet &CastFunctionSet::Get(ClientContext &context) {
	return DBConfig::GetConfig(context).GetCastFunctions();
}

const CastFunctionSet &CastFunctionSet::Get(const ClientContext &context) {
	return DBConfig::GetConfig(context).GetCastFunctions();
}

CollationBinding &CollationBinding::Get(ClientContext &context) {
	return DBConfig::GetConfig(context).GetCollationBinding();
}

CastFunctionSet &CastFunctionSet::Get(DatabaseInstance &db) {
	return DBConfig::GetConfig(db).GetCastFunctions();
}

CollationBinding &CollationBinding::Get(DatabaseInstance &db) {
	return DBConfig::GetConfig(db).GetCollationBinding();
}

BoundCastInfo CastFunctionSet::GetCastFunction(const LogicalType &source, const LogicalType &target,
                                               GetCastFunctionInput &get_input) {
	if (source == target) {
		BoundCastInfo result(DefaultCasts::NopCast);
		result.SetStatisticsCallback(CastStatistics::Propagate);
		return result;
	}
	if (registration_probe) {
		// VARIANT selects additional casts from runtime values.
		registered_cast_found |=
		    source.id() == LogicalTypeId::VARIANT || registration_probe->HasRegisteredCast(source, target);
	}
	auto bind_cast = [&](const BindCastFunction &bind_function) {
		BindCastInput input(*this, bind_function.info.get(), get_input.context);
		input.query_location = get_input.query_location;
		auto result = bind_function.function(input, source, target);
		result.SetStability(LeastStable(result.GetStability(), input.stability));
		return result;
	};

	// Registered casts can have different semantics, so only their own statistics callbacks are valid.
	// A cast provider can ask this set for other casts, so the lookup keeps its registry
	shared_ptr<const CastFunctionRegistry> registry_owner;
	auto current_registry = GetRegistry(registry_owner, true);
	if (current_registry) {
		auto &bind_functions = current_registry->registered_bind_functions;
		for (auto bind_function = bind_functions.rbegin(); bind_function != bind_functions.rend(); bind_function++) {
			auto result = bind_cast(*bind_function);
			if (result.HasFunction()) {
				return result;
			}
		}
	}

	// Built-in casts inherit generic propagation unless they provide a more specific callback.
	auto result = bind_cast(default_bind_function);
	if (result.HasFunction()) {
		if (!result.HasStatisticsCallback()) {
			result.SetStatisticsCallback(CastStatistics::Propagate);
		}
		return result;
	}
	// no cast found: return the default null cast
	return DefaultCasts::TryVectorNullCast;
}

struct CastTypeHashFunction {
	uint64_t operator()(const reference<const LogicalType> &type) const {
		return (uint64_t)type.get().Hash();
	}
};

struct CastTypeEquality {
	bool operator()(const reference<const LogicalType> &a, const reference<const LogicalType> &b) const {
		return a.get() == b.get();
	}
};

//! A map with the types of registered casts as keys, which the casts own
template <class T>
using cast_type_map_t = unordered_map<reference<const LogicalType>, T, CastTypeHashFunction, CastTypeEquality>;

//! Looks a type up that the caller owns
template <class MAP>
static auto FindType(MAP &map, const LogicalType &type) -> decltype(map.find(type)) {
	return map.find(type);
}

template <class MAP>
static auto RelaxedTypeMatch(MAP &map, const LogicalType &type) -> decltype(map.find(type)) {
	D_ASSERT(map.find(type) == map.end()); // we shouldn't be here
	switch (type.id()) {
	case LogicalTypeId::LIST:
		return FindType(map, LogicalType::LIST(LogicalType::ANY));
	case LogicalTypeId::STRUCT:
		return FindType(map, LogicalType::STRUCT({{"any", LogicalType::ANY}}));
	case LogicalTypeId::TUPLE:
		return FindType(map, LogicalType::TUPLE({LogicalType::ANY}));
	case LogicalTypeId::MAP:
		for (auto it = map.begin(); it != map.end(); it++) {
			const auto &entry_type = it->first.get();
			if (entry_type.id() != LogicalTypeId::MAP) {
				continue;
			}
			auto &entry_key_type = MapType::KeyType(entry_type);
			auto &entry_val_type = MapType::ValueType(entry_type);
			if ((entry_key_type == LogicalType::ANY || entry_key_type == MapType::KeyType(type)) &&
			    (entry_val_type == LogicalType::ANY || entry_val_type == MapType::ValueType(type))) {
				return it;
			}
		}
		return map.end();
	case LogicalTypeId::UNION:
		return FindType(map, LogicalType::UNION({{"any", LogicalType::ANY}}));
	case LogicalTypeId::ARRAY:
		return FindType(map, LogicalType::ARRAY(LogicalType::ANY, optional_idx()));
	case LogicalTypeId::DECIMAL:
		return FindType(map, LogicalTypeId::DECIMAL);
	case LogicalTypeId::ENUM:
		return FindType(map, LogicalTypeId::ENUM);
	case LogicalTypeId::GEOMETRY: {
		// a GEOMETRY with a CRS matches the casts of the GEOMETRY without a CRS
		auto entry = FindType(map, LogicalType::GEOMETRY());
		if (entry != map.end()) {
			return entry;
		}
		return FindType(map, LogicalType::ANY);
	}
	default:
		return FindType(map, LogicalType::ANY);
	}
}

struct MapCastInfo : public BindCastInfo {
public:
	typedef cast_type_map_t<reference<const MapCastNode>> target_type_map_t;
	typedef type_id_map_t<shared_ptr<const target_type_map_t>> target_type_id_map_t;
	typedef cast_type_map_t<shared_ptr<const target_type_id_map_t>> source_type_map_t;

	optional_ptr<const MapCastNode> GetEntry(const LogicalType &source, const LogicalType &target) const {
		auto source_type_id_entry = casts.find(source.id());
		if (source_type_id_entry == casts.end()) {
			source_type_id_entry = casts.find(LogicalTypeId::ANY);
			if (source_type_id_entry == casts.end()) {
				return nullptr;
			}
		}

		auto &source_type_entries = *source_type_id_entry->second;
		auto source_type_entry = source_type_entries.find(source);
		if (source_type_entry == source_type_entries.end()) {
			source_type_entry = RelaxedTypeMatch(source_type_entries, source);
			if (source_type_entry == source_type_entries.end()) {
				return nullptr;
			}
		}

		auto &target_type_id_entries = *source_type_entry->second;
		auto target_type_id_entry = target_type_id_entries.find(target.id());
		if (target_type_id_entry == target_type_id_entries.end()) {
			target_type_id_entry = target_type_id_entries.find(LogicalTypeId::ANY);
			if (target_type_id_entry == target_type_id_entries.end()) {
				return nullptr;
			}
		}

		auto &target_type_entries = *target_type_id_entry->second;
		auto target_type_entry = target_type_entries.find(target);
		if (target_type_entry == target_type_entries.end()) {
			target_type_entry = RelaxedTypeMatch(target_type_entries, target);
			if (target_type_entry == target_type_entries.end()) {
				return nullptr;
			}
		}

		return &target_type_entry->second.get();
	}

	//! Whether a cast is registered for exactly these two types
	bool HasEntry(const LogicalType &source, const LogicalType &target) const {
		auto source_type_id_entry = casts.find(source.id());
		if (source_type_id_entry == casts.end()) {
			return false;
		}
		auto source_type_entry = source_type_id_entry->second->find(source);
		if (source_type_entry == source_type_id_entry->second->end()) {
			return false;
		}
		auto target_type_id_entry = source_type_entry->second->find(target.id());
		if (target_type_id_entry == source_type_entry->second->end()) {
			return false;
		}
		return target_type_id_entry->second->find(target) != target_type_id_entry->second->end();
	}

	//! Adds a cast to the copy of a published map, which has none for the two types. The maps on the way to the
	//! cast are copied, the others stay shared with the published map and keep their order
	void AddEntry(const MapCastNode &node) {
		// the keys of the maps refer to the types of the cast
		auto &source = node.source;
		auto &target = node.target;
		D_ASSERT(!HasEntry(source, target));
		auto source_types = CopyMap(casts[source.id()]);
		auto target_type_ids = CopyMap((*source_types)[source]);
		auto target_types = CopyMap((*target_type_ids)[target.id()]);
		target_types->insert(make_pair(reference<const LogicalType>(target), reference<const MapCastNode>(node)));
		(*target_type_ids)[target.id()] = std::move(target_types);
		(*source_types)[source] = std::move(target_type_ids);
		casts[source.id()] = std::move(source_types);
	}

private:
	template <class MAP>
	static shared_ptr<MAP> CopyMap(const shared_ptr<const MAP> &map) {
		return map ? make_shared_ptr<MAP>(*map) : make_shared_ptr<MAP>();
	}

private:
	type_id_map_t<shared_ptr<const source_type_map_t>> casts;
};

bool CastFunctionSet::HasRegisteredCast(const LogicalType &source, const LogicalType &target) const {
	shared_ptr<const CastFunctionRegistry> registry_owner;
	auto current_registry = GetRegistry(registry_owner, false);
	return current_registry && current_registry->map_info && current_registry->map_info->GetEntry(source, target);
}

bool CastFunctionSet::CanOverrideDefaultCast(const LogicalType &source, const LogicalType &target) const {
	if (source == target) {
		return false;
	}
	{
		shared_ptr<const CastFunctionRegistry> registry_owner;
		auto current_registry = GetRegistry(registry_owner, false);
		if (!current_registry || !current_registry->map_info) {
			return false;
		}
		if (current_registry->map_info->GetEntry(source, target)) {
			return true;
		}
	}
	CastFunctionSet probe;
	probe.registration_probe = this;
	GetCastFunctionInput input;
	probe.GetCastFunction(source, target, input);
	return probe.registered_cast_found;
}

int64_t CastFunctionSet::ImplicitCastCost(optional_ptr<ClientContext> context, const LogicalType &source,
                                          const LogicalType &target) {
	if (registration_probe && registration_probe->HasRegisteredCast(source, target)) {
		registered_cast_found = true;
	}
	// check if a cast has been registered
	shared_ptr<const CastFunctionRegistry> registry_owner;
	auto current_registry = GetRegistry(registry_owner, false);
	if (current_registry && current_registry->map_info) {
		auto entry = current_registry->map_info->GetEntry(source, target);
		if (entry) {
			return entry->implicit_cast_cost;
		}
	}
	// if not, fallback to the default implicit cast rules
	auto score = CastRules::ImplicitCast(source, target);
	if (score < 0 && source.id() != LogicalTypeId::BLOB && target.id() == LogicalTypeId::VARCHAR) {
		bool old_implicit_casting = false;
		if (context) {
			old_implicit_casting = Settings::Get<OldImplicitCastingSetting>(*context);
		} else if (config) {
			old_implicit_casting = Settings::Get<OldImplicitCastingSetting>(*config);
		}
		if (old_implicit_casting) {
			// very high cost to avoid choosing this cast if any other option is available
			// (it should be more costly than casting to TEMPLATE if that is available)
			score = 10000000000;
		}
	}
	return score;
}

int64_t CastFunctionSet::ImplicitCastCost(ClientContext &context, const LogicalType &source,
                                          const LogicalType &target) {
	return CastFunctionSet::Get(context).ImplicitCastCost(&context, source, target);
}

int64_t CastFunctionSet::ImplicitCastCost(DatabaseInstance &db, const LogicalType &source, const LogicalType &target) {
	return CastFunctionSet::Get(db).ImplicitCastCost(nullptr, source, target);
}

static BoundCastInfo MapCastFunction(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	D_ASSERT(input.info);
	auto &map_info = input.info->Cast<MapCastInfo>();
	auto entry = map_info.GetEntry(source, target);
	if (entry) {
		if (entry->bind_function) {
			return entry->bind_function(input, source, target);
		}
		return entry->cast_info.Copy();
	}
	return nullptr;
}

void CastFunctionSet::RegisterCastFunction(const LogicalType &source, const LogicalType &target, BoundCastInfo function,
                                           int64_t implicit_cast_cost) {
	RegisterCastFunction(source, target, MapCastNode(std::move(function), implicit_cast_cost));
}

void CastFunctionSet::RegisterCastFunction(const LogicalType &source, const LogicalType &target,
                                           bind_cast_function_t bind_function, int64_t implicit_cast_cost) {
	RegisterCastFunction(source, target, MapCastNode(bind_function, implicit_cast_cost));
}

CastFunctionRegistry::CastFunctionRegistry(const CastFunctionRegistry &other) : combine_rules(other.combine_rules) {
	if (other.map_info) {
		// the cast map is the only cast provider
		D_ASSERT(other.registered_bind_functions.size() == 1);
		auto info = make_uniq<MapCastInfo>(*other.map_info);
		map_info = info.get();
		registered_bind_functions.emplace_back(MapCastFunction, std::move(info));
	}
}

shared_ptr<CastFunctionRegistry>
CastFunctionSet::CopyRegistry(const shared_ptr<const CastFunctionRegistry> &current) const {
	if (!current) {
		return make_shared_ptr<CastFunctionRegistry>(combine_rules);
	}
	return make_shared_ptr<CastFunctionRegistry>(*current);
}

bool CastFunctionSet::TryPublishRegistry(const shared_ptr<const CastFunctionRegistry> &current,
                                         shared_ptr<const CastFunctionRegistry> &new_registry,
                                         unique_ptr<MapCastNode> &new_cast) {
	lock_guard<mutex> guard(registry_lock);
	if (registry.get() != current.get()) {
		return false;
	}
	if (new_cast) {
		registered_casts.push_back(std::move(new_cast));
	}
	registry.swap(new_registry);
	published_registry.store(registry.get(), std::memory_order_release);
	return true;
}

CastFunctionSet::~CastFunctionSet() {
}

#ifndef __MINGW32__
#ifndef __MVS__
//! Whether the thread gave up its registry at its end. A bool needs no thread_local destructor, so a lookup that runs
//! after that can read it
static thread_local bool thread_registry_closed = false; // NOLINT
#endif

//! The registry that a thread read last
struct ThreadCastFunctionRegistry {
	~ThreadCastFunctionRegistry() {
#ifndef __MVS__
		thread_registry_closed = true;
#endif
	}

	shared_ptr<const CastFunctionRegistry> registry;
};
#endif

optional_ptr<const CastFunctionRegistry> CastFunctionSet::GetRegistry(shared_ptr<const CastFunctionRegistry> &owner,
                                                                      bool keep) const {
	if (!published_registry.load(std::memory_order_acquire)) {
		return nullptr;
	}
#ifndef __MINGW32__
// Cache of the registry - used to allow lock-free lookups in a thread-safe manner, as for the global settings
#ifdef __MVS__
	static __tlssim<ThreadCastFunctionRegistry> thread_registry_impl;
	auto &thread_registry = (*thread_registry_impl.access()).registry;
	{
#else
	if (!thread_registry_closed) {
		thread_local ThreadCastFunctionRegistry thread_registry_holder;
		auto &thread_registry = thread_registry_holder.registry;
#endif
		// the thread keeps the registry it holds alive, so no other registry has its address
		if (thread_registry.get() != published_registry.load(std::memory_order_acquire)) {
			// out-of-date, refresh the cache
			shared_ptr<const CastFunctionRegistry> current_registry;
			{
				lock_guard<mutex> guard(registry_lock);
				current_registry = registry;
			}
			// the registry that the thread held owns no cast and no type, so giving it up runs no other code
			thread_registry = std::move(current_registry);
		}
		if (keep) {
			owner = thread_registry;
		}
		return thread_registry.get();
	}
#endif
	// without a registry of the thread the lookup holds its own
	lock_guard<mutex> guard(registry_lock);
	owner = registry;
	return owner.get();
}

void CastFunctionSet::RegisterCastFunction(const LogicalType &source, const LogicalType &target, MapCastNode node) {
	auto new_cast = make_uniq<MapCastNode>(std::move(node));
	new_cast->source = source;
	new_cast->target = target;
	auto &cast = *new_cast;
	while (true) {
		// the changed copy is made without the lock: comparing two types can run code that looks casts up
		shared_ptr<const CastFunctionRegistry> current_registry;
		{
			lock_guard<mutex> guard(registry_lock);
			current_registry = registry;
		}
		if (current_registry && current_registry->map_info && current_registry->map_info->HasEntry(source, target)) {
			// the two types have a cast
			return;
		}
		auto changed_registry = CopyRegistry(current_registry);
		if (!changed_registry->map_info) {
			// create the cast map and the cast map function
			auto info = make_uniq<MapCastInfo>();
			changed_registry->map_info = info.get();
			changed_registry->registered_bind_functions.emplace_back(MapCastFunction, std::move(info));
		}
		changed_registry->map_info->AddEntry(cast);
		shared_ptr<const CastFunctionRegistry> new_registry = std::move(changed_registry);
		if (TryPublishRegistry(current_registry, new_registry, new_cast)) {
			return;
		}
		// another registration came first
	}
}

void CastFunctionSet::RegisterCombineTypesRule(CombineTypesRule rule) {
	unique_ptr<MapCastNode> no_cast;
	while (true) {
		shared_ptr<const CastFunctionRegistry> current_registry;
		{
			lock_guard<mutex> guard(registry_lock);
			current_registry = registry;
		}
		auto changed_registry = CopyRegistry(current_registry);
		// newest extension first, ahead of built-ins
		changed_registry->combine_rules.insert(changed_registry->combine_rules.begin(), rule);
		shared_ptr<const CastFunctionRegistry> new_registry = std::move(changed_registry);
		if (TryPublishRegistry(current_registry, new_registry, no_cast)) {
			return;
		}
		// another registration came first
	}
}

bool CastFunctionSet::TryCombineTypes(const vector<CombineTypesRule> &rules, LogicalTypeResolver &resolver,
                                      const LogicalType &left, const LogicalType &right, LogicalType &result,
                                      bool &success) {
	// first matching rule wins
	for (auto &rule : rules) {
		if (rule.matches(left, right)) {
			success = rule.function(resolver, left, right, result);
			return true;
		}
	}
	return false;
}

bool CastFunctionSet::TryCombineTypes(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                                      LogicalType &result, bool &success) {
	// a rule can combine other types through this set, so the call keeps its registry
	shared_ptr<const CastFunctionRegistry> registry_owner;
	auto current_registry = GetRegistry(registry_owner, true);
	auto &rules = current_registry ? current_registry->combine_rules : combine_rules;
	return TryCombineTypes(rules, resolver, left, right, result, success);
}

} // namespace duckdb
