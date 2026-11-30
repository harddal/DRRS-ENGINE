#include "Engine/Physics/Ragdoll/RagdollProfile.h"

#include <spdlog/spdlog.h>
#include <tinyxml2.h>

#include <cstdio>
#include <vector>

using namespace tinyxml2;

namespace
{
    bool readVec3(const XMLElement* e, const char* attr, irr::core::vector3df& out)
    {
        const char* text = e->Attribute(attr);
        if (!text)
            return false;

        float x = 0.0f, y = 0.0f, z = 0.0f;
        if (sscanf(text, "%f %f %f", &x, &y, &z) != 3)
        {
            spdlog::warn("RagdollProfile: '{}' is not three numbers: \"{}\"", attr, text);
            return false;
        }

        out.set(x, y, z);
        return true;
    }

    // Only touches what the element actually carries, so the same function
    // reads a fresh <body> and applies an <override> on top of an existing one.
    void readString(const XMLElement* e, const char* attr, std::string& out)
    {
        if (const char* text = e->Attribute(attr))
            out = text;
    }

    void readBody(const XMLElement* b, RagdollBodySpec& spec)
    {
        readString(b, "joint",  spec.joint);
        readString(b, "parent", spec.parent);
        readString(b, "from",   spec.from);
        readString(b, "to",     spec.to);

        if (readVec3(b, "axis", spec.axis))          spec.hasAxis = true;
        if (readVec3(b, "a",    spec.a))             spec.hasA    = true;
        if (readVec3(b, "b",    spec.b))             spec.hasB    = true;
        if (readVec3(b, "capsuleCentre", spec.capsuleCentre)) spec.hasCapsuleCentre = true;

        // Named endpoints in an override replace generated coordinates.
        if (b->Attribute("from")) spec.hasA = b->Attribute("a") != nullptr;
        if (b->Attribute("to"))   spec.hasB = b->Attribute("b") != nullptr;

        b->QueryFloatAttribute("extend",     &spec.extend);
        b->QueryFloatAttribute("length",     &spec.length);
        b->QueryFloatAttribute("radius",     &spec.radius);
        b->QueryFloatAttribute("halfHeight", &spec.halfHeight);
        b->QueryFloatAttribute("density",    &spec.density);

        if (const XMLElement* j = b->FirstChildElement("joint"))
        {
            RagdollJointSpec& lim = spec.limits;
            j->QueryFloatAttribute("swingY",  &lim.swingY);
            j->QueryFloatAttribute("swingZ",  &lim.swingZ);
            j->QueryFloatAttribute("twistLo", &lim.twistLo);
            j->QueryFloatAttribute("twistHi", &lim.twistHi);
            j->QueryFloatAttribute("centre",  &lim.centre);
            if (readVec3(j, "bend", lim.bend))
                lim.hasBend = true;
        }
    }

    std::string vec3(const irr::core::vector3df& v)
    {
        char buf[96];
        snprintf(buf, sizeof(buf), "%.4f %.4f %.4f", v.X, v.Y, v.Z);
        return buf;
    }

    void setFloat(XMLElement* e, const char* attr, float v)
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.4g", v);
        e->SetAttribute(attr, buf);
    }

    // tinyxml2 v3 has no DeepClone. An override is at most two levels deep
    // (<override><joint/></override>), so two shallow clones are exact.
    XMLNode* cloneTwoLevels(const XMLElement* src, XMLDocument& doc)
    {
        XMLNode* copy = src->ShallowClone(&doc);
        for (const XMLNode* child = src->FirstChild(); child; child = child->NextSibling())
            copy->InsertEndChild(child->ShallowClone(&doc));
        return copy;
    }
}

std::string RagdollProfile::sidecarPath(const std::string& meshPath)
{
    const size_t dot   = meshPath.find_last_of('.');
    const size_t slash = meshPath.find_last_of("/\\");

    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return meshPath + ".ragdoll";

    return meshPath.substr(0, dot) + ".ragdoll";
}

bool RagdollProfile::load(const std::string& file)
{
    path = file;
    bodies.clear();
    generated = false;

    XMLDocument doc;
    if (doc.LoadFile(file.c_str()) != XML_NO_ERROR)
        return false;

    const XMLElement* root = doc.FirstChildElement("ragdoll");
    if (!root)
    {
        spdlog::warn("RagdollProfile: '{}' has no <ragdoll> root", file);
        return false;
    }

    root->QueryFloatAttribute("totalMass",    &totalMass);
    root->QueryFloatAttribute("maxMassRatio", &maxMassRatio);
    root->QueryBoolAttribute("generated",     &generated);

    for (const XMLElement* b = root->FirstChildElement("body"); b; b = b->NextSiblingElement("body"))
    {
        RagdollBodySpec spec;
        readBody(b, spec);

        if (spec.joint.empty())
        {
            spdlog::warn("RagdollProfile: '{}' has a <body> with no joint - skipped", file);
            continue;
        }

        bodies.push_back(spec);
    }

    // Overrides, applied in file order after every generated body is in.
    for (const XMLElement* o = root->FirstChildElement("override"); o; o = o->NextSiblingElement("override"))
    {
        const char* joint = o->Attribute("joint");
        if (!joint || !*joint)
        {
            spdlog::warn("RagdollProfile: '{}' has an <override> with no joint - skipped", file);
            continue;
        }

        size_t found = bodies.size();
        for (size_t i = 0; i < bodies.size(); ++i)
            if (bodies[i].joint == joint)
                found = i;

        bool remove = false;
        o->QueryBoolAttribute("remove", &remove);

        if (remove)
        {
            if (found < bodies.size())
                bodies.erase(bodies.begin() + found);
            continue;
        }

        if (found < bodies.size())
        {
            readBody(o, bodies[found]);
        }
        else
        {
            RagdollBodySpec spec;
            readBody(o, spec);
            bodies.push_back(spec);
        }
    }

    if (bodies.empty())
    {
        spdlog::warn("RagdollProfile: '{}' defines no bodies", file);
        return false;
    }

    return true;
}

bool RagdollProfile::save(const std::string& file) const
{
    // Collect the overrides from whatever is on disk now, before it is replaced.
    XMLDocument previous;
    std::vector<const XMLElement*> overrides;
    if (previous.LoadFile(file.c_str()) == XML_NO_ERROR)
    {
        if (const XMLElement* root = previous.FirstChildElement("ragdoll"))
            for (const XMLElement* o = root->FirstChildElement("override"); o; o = o->NextSiblingElement("override"))
                overrides.push_back(o);
    }

    XMLDocument doc;
    doc.InsertEndChild(doc.NewDeclaration());
    doc.InsertEndChild(doc.NewComment(
        "\n    GENERATED by RagdollGenerator ('ragdoll_generate write'). Regenerating REPLACES\n"
        "    every <body>. Put hand edits in <override joint=\"...\"> elements at the end:\n"
        "    they are carried across regeneration verbatim and applied on top.\n"
        "    Mesh space, metres, degrees. See RagdollProfile.h for the attributes.\n"));

    XMLElement* root = doc.NewElement("ragdoll");
    root->SetAttribute("version", 1);
    root->SetAttribute("generated", generated ? 1 : 0);
    if (totalMass > 0.0f)
        setFloat(root, "totalMass", totalMass);
    setFloat(root, "maxMassRatio", maxMassRatio);
    doc.InsertEndChild(root);

    for (const RagdollBodySpec& s : bodies)
    {
        XMLElement* b = doc.NewElement("body");
        b->SetAttribute("joint", s.joint.c_str());
        if (!s.parent.empty()) b->SetAttribute("parent", s.parent.c_str());
        if (!s.from.empty())   b->SetAttribute("from",   s.from.c_str());
        if (!s.to.empty())     b->SetAttribute("to",     s.to.c_str());
        if (s.hasA)            b->SetAttribute("a",      vec3(s.a).c_str());
        if (s.hasB)            b->SetAttribute("b",      vec3(s.b).c_str());
        if (s.hasCapsuleCentre) b->SetAttribute("capsuleCentre", vec3(s.capsuleCentre).c_str());
        if (s.hasAxis)         b->SetAttribute("axis",   vec3(s.axis).c_str());
        if (s.extend > 0.0f)   setFloat(b, "extend", s.extend);
        if (s.length > 0.0f)   setFloat(b, "length", s.length);
        setFloat(b, "radius", s.radius);
        if (s.halfHeight >= 0.0f) setFloat(b, "halfHeight", s.halfHeight);
        if (s.density != 1.0f)    setFloat(b, "density", s.density);

        const RagdollJointSpec& l = s.limits;
        XMLElement* j = doc.NewElement("joint");
        setFloat(j, "swingY",  l.swingY);
        setFloat(j, "swingZ",  l.swingZ);
        setFloat(j, "twistLo", l.twistLo);
        setFloat(j, "twistHi", l.twistHi);
        if (l.hasBend)
        {
            j->SetAttribute("bend", vec3(l.bend).c_str());
            setFloat(j, "centre", l.centre);
        }
        b->InsertEndChild(j);

        root->InsertEndChild(b);
    }

    if (!overrides.empty())
    {
        root->InsertEndChild(doc.NewComment(" hand edits - preserved across regeneration "));
        for (const XMLElement* o : overrides)
            root->InsertEndChild(cloneTwoLevels(o, doc));
    }

    if (doc.SaveFile(file.c_str()) != XML_NO_ERROR)
    {
        spdlog::error("RagdollProfile: could not write '{}'", file);
        return false;
    }

    return true;
}

bool RagdollProfile::writeOverrides(const std::string& file, const EditMap& body, const EditMap& limits)
{
    XMLDocument doc;
    if (doc.LoadFile(file.c_str()) != XML_NO_ERROR)
    {
        spdlog::error("RagdollProfile: cannot write overrides - '{}' does not load", file);
        return false;
    }

    XMLElement* root = doc.FirstChildElement("ragdoll");
    if (!root)
        return false;

    auto overrideFor = [&](const std::string& joint) -> XMLElement*
    {
        for (XMLElement* o = root->FirstChildElement("override"); o; o = o->NextSiblingElement("override"))
            if (const char* j = o->Attribute("joint"))
                if (joint == j)
                    return o;

        XMLElement* o = doc.NewElement("override");
        o->SetAttribute("joint", joint.c_str());
        root->InsertEndChild(o);
        return o;
    };

    for (const auto& j : body)
    {
        XMLElement* o = overrideFor(j.first);
        for (const auto& a : j.second)
            setFloat(o, a.first.c_str(), a.second);
    }

    for (const auto& j : limits)
    {
        XMLElement* o = overrideFor(j.first);
        XMLElement* lim = o->FirstChildElement("joint");
        if (!lim)
        {
            lim = doc.NewElement("joint");
            o->InsertEndChild(lim);
        }
        for (const auto& a : j.second)
            setFloat(lim, a.first.c_str(), a.second);
    }

    if (doc.SaveFile(file.c_str()) != XML_NO_ERROR)
    {
        spdlog::error("RagdollProfile: could not write '{}'", file);
        return false;
    }
    return true;
}
