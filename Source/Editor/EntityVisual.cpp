#include "Editor/EntityVisual.h"

#include "Editor/PropIconCache.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"

#include <irrlicht/source/Irrlicht/COpenGLTexture.h>

#include <boost/filesystem.hpp>
#include <spdlog/spdlog.h>
#include <tinyxml2.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <unordered_map>

#undef max
#undef min

using tinyxml2::XMLElement;

namespace EntityVisual
{
namespace
{
    std::unordered_map<std::string, Info> s_infos;

    std::string normalizeSlashes(std::string p)
    {
        std::replace(p.begin(), p.end(), '\\', '/');
        return p;
    }

    std::string childText(const XMLElement* parent, const char* name)
    {
        const XMLElement* e = parent ? parent->FirstChildElement(name) : nullptr;
        const char* text = e ? e->GetText() : nullptr;
        return text ? std::string(text) : std::string();
    }

    // A component's fields sit inside the <value0> cereal wraps every object in.
    const XMLElement* component(const XMLElement* entity, const char* name)
    {
        const XMLElement* e = entity->FirstChildElement(name);
        return e ? e->FirstChildElement("value0") : nullptr;
    }

    // The .obj behind a "_primitive_*" name, matching what
    // RenderSystem::setMeshComponentData / setDebugMeshComponentData load. An
    // unknown name falls back to the cube, as it does there.
    std::string primitiveFile(const std::string& name)
    {
        const std::string root = "content/mesh/primitive/";
        if (name == "_primitive_sphere")             return root + "sphere.obj";
        if (name == "_primitive_cylinder")           return root + "cylinder.obj";
        if (name == "_primitive_double_tetrahedron") return root + "double_tetrahedron.obj";
        return root + "cube.obj";
    }

    void resolveMesh(Info& info, const std::string& mesh)
    {
        info.primitive = !mesh.empty() && mesh[0] == '_';
        info.meshPath  = info.primitive ? primitiveFile(mesh) : normalizeSlashes(mesh);

        boost::system::error_code ec;
        info.meshMissing = !boost::filesystem::exists(info.meshPath, ec);
        if (!info.meshMissing)
            info.iconKey = info.meshPath;
    }

    // Texture assignments the entity makes on top of the mesh's own materials.
    void addTexture(PropIconCache::Look& look, int slot, const std::string& path)
    {
        if (!path.empty())
            look.textures.emplace_back(slot, normalizeSlashes(path));
    }

    // Give the entity an icon of its own when it re-textures the mesh. Without
    // overrides the mesh's icon is already right, and sharing it means the prop
    // menu and every other preset on that mesh reuse one bake.
    void useOwnLook(Info& info, PropIconCache::Look& look, const std::string& entPath)
    {
        if (info.iconKey.empty() || look.textures.empty())
            return;

        look.mesh   = info.meshPath;
        look.source = entPath;
        PropIconCache::setLook(entPath, look);
        info.iconKey = entPath;
    }

    Info parse(const std::string& entStem)
    {
        Info info;
        const std::string entPath = normalizeSlashes(_asset_ent(entStem));

        tinyxml2::XMLDocument xml;
        if (xml.LoadFile(entPath.c_str()) != tinyxml2::XML_NO_ERROR)
        {
            spdlog::warn("EntityVisual: could not parse '{}'", entPath);
            return info;
        }

        const XMLElement* root   = xml.FirstChildElement("cereal");
        const XMLElement* entity = root ? root->FirstChildElement("entity") : nullptr;
        if (!entity)
            return info;

        PropIconCache::Look look;

        const std::string mesh = childText(component(entity, "mesh"), "mesh");
        if (!mesh.empty())
        {
            const XMLElement* mc = component(entity, "mesh");
            info.kind = Kind::MESH;
            resolveMesh(info, mesh);

            int slot = 0;
            if (const XMLElement* list = mc->FirstChildElement("textures"))
                for (const XMLElement* t = list->FirstChildElement(); t; t = t->NextSiblingElement())
                    addTexture(look, slot++, t->GetText() ? t->GetText() : "");

            addTexture(look, SLOT_NORMAL,    childText(mc, "texNormal"));
            addTexture(look, SLOT_ROUGHNESS, childText(mc, "texRoughness"));
            addTexture(look, SLOT_METALLIC,  childText(mc, "texMetallic"));
            addTexture(look, SLOT_EMISSION,  childText(mc, "texEmission"));
            useOwnLook(info, look, entPath);
            return info;
        }

        const std::string sprite = childText(component(entity, "debugsprite"), "sprite");
        if (!sprite.empty())
        {
            info.kind = Kind::SPRITE;

            // Checked here so a bad path is not retried from disk every frame.
            const std::string path = normalizeSlashes(g_texture_path + sprite);
            boost::system::error_code ec;
            if (boost::filesystem::exists(path, ec))
                info.spritePath = path;

            if (const XMLElement* light = component(entity, "light"))
            {
                const char* names[3] = { "color_diffuse.r", "color_diffuse.g", "color_diffuse.b" };
                for (int i = 0; i < 3; ++i)
                {
                    const std::string v = childText(light, names[i]);
                    if (!v.empty())
                        info.tint[i] = std::min(1.0f, std::max(0.0f,
                            static_cast<float>(std::atof(v.c_str()))));
                }
            }
            return info;
        }

        if (const XMLElement* dm = component(entity, "debugmesh"))
        {
            info.kind = Kind::DEBUG_MESH;
            const std::string name = childText(dm, "mesh");
            resolveMesh(info, name.empty() ? "_primitive_cube" : name);
            addTexture(look, SLOT_DIFFUSE, childText(dm, "texture"));
            useOwnLook(info, look, entPath);
        }
        return info;
    }
}

const Info& get(const std::string& entStem)
{
    auto it = s_infos.find(entStem);
    if (it == s_infos.end())
        it = s_infos.emplace(entStem, parse(entStem)).first;
    return it->second;
}

unsigned int iconFor(const Info& info)
{
    if (info.kind == Kind::SPRITE)
    {
        if (info.spritePath.empty())
            return 0;

        // Looked up every time rather than remembered: the driver owns the
        // texture and may drop it on a scene change.
        irr::video::ITexture* tex =
            RenderManager::Get()->driver()->getTexture(info.spritePath.c_str());
        return tex ? static_cast<irr::video::COpenGLTexture*>(tex)->getOpenGLTextureName() : 0;
    }
    return info.iconKey.empty() ? 0 : PropIconCache::iconFor(info.iconKey);
}

void invalidate()
{
    s_infos.clear();
}

} // namespace EntityVisual
