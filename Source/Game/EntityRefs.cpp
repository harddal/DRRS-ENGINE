#include "EntityRefs.h"

#include <algorithm>
#include <cctype>
#include <utility>

#include "Engine/Brush/BrushData.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/World/WorldManager.h"
#include "Game/Behavior/BehaviorFactory.h"
#include "Game/Components.h"
#include "Game/LogicLinks.h"

namespace EntityRefs
{

namespace
{
	const char* kNullSentinel = "null"; // TriggerZoneComponent's "no entity"

	Ref stringRef(Category category, bool isList, const char* label, std::string* field, bool readOnly = false)
	{
		Ref r;
		r.category   = category;
		r.isList     = isList;
		r.trimTokens = false;
		r.readOnly   = readOnly;
		r.label      = label;
		r.get        = [field]() { return *field; };
		r.set        = [field](const std::string& v) { *field = v; };
		return r;
	}

	std::string trimmed(const std::string& s)
	{
		const size_t b = s.find_first_not_of(" \t");
		if (b == std::string::npos)
			return std::string();
		const size_t e = s.find_last_not_of(" \t");
		return s.substr(b, e - b + 1);
	}

	// Which properties of a behaviour type are entity references. Learned from a
	// throwaway instance (constructors only assign defaults) and cached, because
	// the F8 arrows enumerate refs every frame and the editor never has a live
	// behaviour object to ask.
	struct RefProp { std::string name; bool isList; };

	const std::vector<RefProp>& behaviorRefSchema(const std::string& type)
	{
		static std::unordered_map<std::string, std::vector<RefProp>> cache;

		auto it = cache.find(type);
		if (it != cache.end())
			return it->second;

		std::vector<RefProp> schema;
		if (auto probe = BehaviorFactory::Get().create(type))
		{
			for (const auto& p : probe->getProperties())
			{
				if (p.type == BehaviorPropType::ENTITY || p.type == BehaviorPropType::ENTITY_LIST)
					schema.push_back({ p.name, p.type == BehaviorPropType::ENTITY_LIST });
			}
		}
		return cache.emplace(type, std::move(schema)).first->second;
	}

	void forEachBehaviorRef(BehaviorComponent& bc, const RefVisitor& fn)
	{
		// Game mode: the live member is the truth (save() serializes from it).
		if (bc.behavior)
		{
			for (const auto& p : bc.behavior->getProperties())
			{
				if (p.type != BehaviorPropType::ENTITY && p.type != BehaviorPropType::ENTITY_LIST)
					continue;

				auto* field = static_cast<std::string*>(p.ptr);
				Ref r;
				r.category   = Category::BEHAVIOR;
				r.isList     = p.type == BehaviorPropType::ENTITY_LIST;
				r.trimTokens = r.isList;
				r.readOnly   = false;
				r.label      = p.name;
				r.get        = [field]() { return *field; };
				r.set        = [field, &bc, p](const std::string& v) { *field = v; bc.syncPropertyToMap(p); };
				fn(r);
			}
			return;
		}

		// Editor: only the serialized blob exists.
		for (const auto& rp : behaviorRefSchema(bc.behaviorType))
		{
			bool found = false;
			bc.getSerializedProp(rp.name, &found);
			if (!found)
				continue; // property never written -> default, which names nothing

			const std::string key = rp.name;
			Ref r;
			r.category   = Category::BEHAVIOR;
			r.isList     = rp.isList;
			r.trimTokens = rp.isList;
			r.readOnly   = false;
			r.label      = rp.name;
			r.get        = [&bc, key]() { return bc.getSerializedProp(key); };
			r.set        = [&bc, key](const std::string& v) { bc.setSerializedProp(key, v); };
			fn(r);
		}
	}

	entityid idOf(anax::Entity& e)
	{
		return e.hasComponent<DescriptorComponent>() ? e.getComponent<DescriptorComponent>().id : _entity_null_value;
	}
}

void forEachRef(anax::Entity& entity, const RefVisitor& fn)
{
	if (!entity.isValid())
		return;

	if (entity.hasComponent<LogicComponent>())
	{
		Ref r = stringRef(Category::LOGIC_RECEIVER, true, "Logic receiver", &entity.getComponent<LogicComponent>().receiver);
		fn(r);
	}

	if (entity.hasComponent<TriggerZoneComponent>())
	{
		auto& zone = entity.getComponent<TriggerZoneComponent>();
		Ref detect = stringRef(Category::ZONE_DETECT, false, "Zone detect entity", &zone.entity);
		fn(detect);
		Ref triggered = stringRef(Category::ZONE_TRIGGERED, true, "Zone triggered entity", &zone.triggered_entity);
		fn(triggered);
	}

	if (entity.hasComponent<ConstraintComponent>())
	{
		auto& cc = entity.getComponent<ConstraintComponent>();
		Ref a = stringRef(Category::CONSTRAINT_ATTACH, false, "Constraint end A", &cc.attachA);
		fn(a);
		Ref b = stringRef(Category::CONSTRAINT_ATTACH, false, "Constraint end B", &cc.attachB);
		fn(b);
		Ref onBreak = stringRef(Category::CONSTRAINT_RECEIVER, true, "Constraint OnBreak", &cc.receiver);
		fn(onBreak);
	}

	if (entity.hasComponent<ClothComponent>())
	{
		auto& cloth = entity.getComponent<ClothComponent>();
		Ref a = stringRef(Category::CLOTH_ANCHOR, false, "Cloth anchor A", &cloth.def.anchorA);
		fn(a);
		Ref b = stringRef(Category::CLOTH_ANCHOR, false, "Cloth anchor B", &cloth.def.anchorB);
		fn(b);
	}

	if (entity.hasComponent<BehaviorComponent>())
		forEachBehaviorRef(entity.getComponent<BehaviorComponent>(), fn);
}

void forEachBrushRef(Brush& brush, const RefVisitor& fn)
{
	Ref receiver = stringRef(Category::BRUSH_RECEIVER, true, "Brush receiver", &brush.receiver);
	fn(receiver);
	Ref owner = stringRef(Category::BRUSH_OWNER, false, "Brush mover owner", &brush.owner, /*readOnly=*/true);
	fn(owner);
}

std::vector<std::string> targets(const Ref& ref)
{
	std::vector<std::string> out;
	const std::string value = ref.get();
	if (value.empty() || value == kNullSentinel)
		return out;

	if (!ref.isList)
	{
		out.push_back(value);
		return out;
	}

	for (auto& tok : LogicLinks::splitNameList(value))
	{
		std::string t = ref.trimTokens ? trimmed(tok) : tok;
		if (!t.empty())
			out.push_back(std::move(t));
	}
	return out;
}

int rewrite(Ref& ref, const NameMap& renames, bool apply)
{
	if (ref.readOnly || renames.empty())
		return 0;

	const std::string value = ref.get();
	if (value.empty() || value == kNullSentinel)
		return 0;

	if (!ref.isList)
	{
		auto it = renames.find(value);
		if (it == renames.end())
			return 0;
		if (apply)
			ref.set(it->second);
		return 1;
	}

	auto tokens = LogicLinks::splitNameList(value);
	int n = 0;
	for (auto& tok : tokens)
	{
		auto it = renames.find(ref.trimTokens ? trimmed(tok) : tok);
		if (it == renames.end())
			continue;
		++n;
		tok = it->second; // a trimmed list loses the padding on the rewritten token only
	}
	if (apply && n > 0)
		ref.set(LogicLinks::joinNameList(tokens));
	return n;
}

int renameEverywhere(const std::string& from, const std::string& to, bool apply)
{
	if (from.empty() || from == to)
		return 0;

	const NameMap renames{ { from, to } };
	int n = 0;

	for (auto entity : WorldManager::Get()->world()->getEntities())
		forEachRef(entity, [&](Ref& ref) { n += rewrite(ref, renames, apply); });

	if (BrushManager::Get())
		for (Brush& brush : BrushManager::Get()->getAllBrushesMutable())
			forEachBrushRef(brush, [&](Ref& ref) { n += rewrite(ref, renames, apply); });

	return n;
}

std::set<std::string> referencedWithin(const std::vector<entityid>& group)
{
	auto* ms = WorldManager::Get()->managerSystem();

	std::set<std::string> memberNames;
	for (entityid id : group)
	{
		anax::Entity& e = ms->getEntityByID(id);
		if (e.isValid() && e.hasComponent<DescriptorComponent>())
			memberNames.insert(e.getComponent<DescriptorComponent>().name);
	}

	std::set<std::string> referenced;
	for (entityid id : group)
	{
		anax::Entity& e = ms->getEntityByID(id);
		forEachRef(e, [&](Ref& ref)
		{
			for (auto& t : targets(ref))
				if (memberNames.count(t))
					referenced.insert(t);
		});
	}
	return referenced;
}

int applyGroupRenames(const std::vector<entityid>& group, const NameMap& renames)
{
	if (renames.empty())
		return 0;

	auto* ms = WorldManager::Get()->managerSystem();

	// References still hold the ORIGINAL names, so renaming the descriptors
	// first does not disturb the lookup below. Every member sharing a renamed
	// name gets the same new name, preserving any fan-out within the group.
	for (entityid id : group)
	{
		anax::Entity& e = ms->getEntityByID(id);
		if (!e.isValid() || !e.hasComponent<DescriptorComponent>())
			continue;
		auto& desc = e.getComponent<DescriptorComponent>();
		auto it = renames.find(desc.name);
		if (it != renames.end())
			desc.name = it->second;
	}

	int n = 0;
	for (entityid id : group)
	{
		anax::Entity& e = ms->getEntityByID(id);
		forEachRef(e, [&](Ref& ref) { n += rewrite(ref, renames, true); });
	}
	return n;
}

std::string uniqueEntityName(const std::string& base, const std::set<std::string>& reserved)
{
	std::string stem = base.empty() ? std::string("entity") : base;

	const size_t us = stem.find_last_of('_');
	if (us != std::string::npos && us + 1 < stem.size()
		&& std::all_of(stem.begin() + us + 1, stem.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }))
		stem = stem.substr(0, us);

	auto* ms = WorldManager::Get()->managerSystem();
	auto taken = [&](const std::string& n) { return reserved.count(n) > 0 || !ms->getEntitiesByName(n).empty(); };

	if (!base.empty() && !taken(base))
		return base;

	for (int n = 2; n < 100000; ++n)
	{
		const std::string candidate = stem + "_" + std::to_string(n);
		if (!taken(candidate))
			return candidate;
	}
	return stem;
}

}
