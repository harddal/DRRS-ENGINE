#pragma once
#include <memory>
#include <string>
#include <sstream>
#include <anax/Component.hpp>
#include <cereal/cereal.hpp>
#include <cereal/types/string.hpp>
#include "Game/Behavior/EntityBehavior.h"

struct BehaviorComponent : anax::Component
{
    std::string behaviorType;
    std::unique_ptr<EntityBehavior> behavior;

    template <class Archive>
    void save(Archive& archive) const
    {
        archive(CEREAL_NVP(behaviorType));

        std::string props;
        if (behavior)
        {
            for (auto& p : const_cast<EntityBehavior*>(behavior.get())->getProperties())
                props += p.name + "=" + p.toString() + "|";
            if (!props.empty()) props.pop_back();
        }
        else
        {
            props = m_serializedProps;
        }
        archive(cereal::make_nvp("properties", props));
    }

    template <class Archive>
    void load(Archive& archive)
    {
        archive(CEREAL_NVP(behaviorType));
        // Only suppress "node not found" — other exceptions must propagate so the
        // archive's node stack stays balanced (a swallowed post-startNode exception
        // leaves an orphaned node and corrupts all subsequent entity loads).
        try { archive(cereal::make_nvp("properties", m_serializedProps)); }
        catch (const cereal::Exception&) {}
    }

    void applyPropertiesToBehavior()
    {
        if (!behavior || m_serializedProps.empty()) return;
        for (auto& p : behavior->getProperties())
        {
            auto it = m_serializedProps.find(p.name + "=");
            if (it == std::string::npos) continue;
            auto valStart = it + p.name.size() + 1;
            auto valEnd   = m_serializedProps.find('|', valStart);
            p.applyFromString(m_serializedProps.substr(valStart,
                valEnd == std::string::npos ? std::string::npos : valEnd - valStart));
        }
    }

    void syncPropertyToMap(const BehaviorProperty& p)
    {
        // Rebuild the full serialized string so the change is persisted on next save
        if (!behavior) return;
        std::string props;
        for (auto& prop : behavior->getProperties())
            props += prop.name + "=" + prop.toString() + "|";
        if (!props.empty()) props.pop_back();
        m_serializedProps = props;
    }

    // Direct access to one key of the serialized "key=val|key=val" blob, for
    // when no behaviour object exists to go through -- i.e. always in the editor,
    // where BehaviorSystem never builds one. Used by EntityRefs to rename and
    // remap ENTITY / ENTITY_LIST properties. Keys match EXACTLY (unlike the
    // substring find in applyPropertiesToBehavior, where "Route=" would also
    // match inside "Patrol Route=").
    std::string getSerializedProp(const std::string& key, bool* found = nullptr) const
    {
        if (found) *found = false;
        size_t start = 0;
        while (start <= m_serializedProps.size())
        {
            size_t end = m_serializedProps.find('|', start);
            if (end == std::string::npos) end = m_serializedProps.size();
            const size_t eq = m_serializedProps.find('=', start);
            if (eq != std::string::npos && eq < end && m_serializedProps.compare(start, eq - start, key) == 0)
            {
                if (found) *found = true;
                return m_serializedProps.substr(eq + 1, end - eq - 1);
            }
            start = end + 1;
        }
        return std::string();
    }

    // Replaces the key's value, or appends key=value if the key is absent.
    void setSerializedProp(const std::string& key, const std::string& value)
    {
        std::string out;
        bool replaced = false;
        size_t start = 0;
        while (start < m_serializedProps.size())
        {
            size_t end = m_serializedProps.find('|', start);
            if (end == std::string::npos) end = m_serializedProps.size();
            std::string entry = m_serializedProps.substr(start, end - start);
            const size_t eq = entry.find('=');
            if (eq != std::string::npos && entry.compare(0, eq, key) == 0)
            {
                entry = key + "=" + value;
                replaced = true;
            }
            if (!out.empty()) out += '|';
            out += entry;
            start = end + 1;
        }
        if (!replaced)
        {
            if (!out.empty()) out += '|';
            out += key + "=" + value;
        }
        m_serializedProps = out;
    }

    BehaviorComponent() {}

private:
    std::string m_serializedProps;
};
