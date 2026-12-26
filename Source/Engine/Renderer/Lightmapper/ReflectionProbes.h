#pragma once

// ---------------------------------------------------------------------------
// ReflectionProbes - baked local reflections, the run-time half.
//
// A probe is an equirectangular picture of the room around an
// MT_REFLECTION_PROBE marker, ray traced by the lightmap bake (see
// bakeReflectionProbe in LightmapBaker.cpp) and prefiltered into LEVELS
// roughness levels. The bake also measures the room, as an axis-aligned box:
// the shader reflects against that box, so a reflection stays put on the wall it
// belongs to instead of sliding along with the camera, and pixels outside every
// box keep the scene's global env map.
//
// All probes share ONE atlas, so choosing a probe is per pixel: a floor brush
// running through two rooms reflects each of them in the right place. Two raw GL
// units, above the ones RenderManager already uses:
//   16  tProbeMap   the atlas (RGBA16F), TILES_X x TILES_Y tiles
//   17  tProbeData  3 texels per probe: position, box min, box max
//
// The layout constants are mirrored in phong_perpixel.frag's prefix.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

#include "irrlicht.h"

struct ReflectionProbe
{
    irr::core::vector3df position;
    irr::core::vector3df boxMin;
    irr::core::vector3df boxMax;

    // One tile of the atlas: TILE_W x TILE_H linear RGB, all levels included.
    std::vector<float> tile;
};

class ReflectionProbes
{
public:
    static const int MAX_PROBES = 16;
    static const int LEVELS     = 6;     // roughness 0, 0.2 .. 1.0
    static const int BASE_W     = 256;   // level 0; each level halves
    static const int BASE_H     = 128;
    static const int TILE_W     = 258;   // every level carries a 1-texel border
    static const int TILE_H     = 264;
    static const int TILES_X    = 4;
    static const int TILES_Y    = 4;

    static const int UNIT_MAP   = 16;
    static const int UNIT_DATA  = 17;

    // First row of a level inside a tile, border included.
    static int levelOffset(int level) { return 256 - (256 >> level) + 2 * level; }

    static ReflectionProbes& get();

    // Replaces every probe. Smallest room first, so a cupboard inside a hall
    // wins over the hall. Main thread.
    void set(std::vector<ReflectionProbe> probes);
    void clear();

    int  count() const { return static_cast<int>(m_probes.size()); }

    // Binds both units; uploads first when the probes changed. Once per frame.
    void bind();

    // The "probes.bin" pak member. Empty when there are no probes.
    std::vector<uint8_t> serialize() const;
    bool deserialize(const std::vector<uint8_t>& bytes);

private:
    void upload();

    std::vector<ReflectionProbe> m_probes;
    bool     m_dirty   = false;
    unsigned m_texMap  = 0;
    unsigned m_texData = 0;
};
