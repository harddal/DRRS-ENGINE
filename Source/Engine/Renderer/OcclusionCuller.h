#pragma once

// CPU occlusion culling: a small depth image of the level's walls, drawn in
// software once per frame, that answers "is this box completely hidden?" before
// a node costs a draw call.
//
// Why: the frame is bound by draw-call submission, and frustum culling alone
// draws every room lined up behind the wall you are looking at. On sewer.pak
// 88% of the submitted draws were hidden (measured 2026-12-28).
//
// Occluders are the CSG brush chunks' own render triangles, back faces culled -
// exactly what the GPU draws. Nothing is baked or authored, brush edits apply on
// the next frame, and doors (mover brushes are entities, not chunks) never
// occlude. Same frame, same camera, so there is no one-frame-late popping.
//
// Every shortcut errs towards "visible": small occluder triangles are dropped,
// each pixel stores the FARTHEST depth the wall has inside it, and a tested box
// uses its nearest point over a rectangle grown by a pixel. The one thing it can
// miss is an object seen only through a gap narrower than a pixel of this image.
//
// This class knows nothing about the scene; RenderManager feeds it.

#include <vector>

#include "irrlicht.h"

class OcclusionCuller
{
public:
    static constexpr int WIDTH  = 384;
    static constexpr int HEIGHT = 216;
    static constexpr int TILE   = 8;                 // both dimensions divide by it
    static constexpr int TILES_X = WIDTH / TILE;
    static constexpr int TILES_Y = HEIGHT / TILE;

    // Triangles smaller than this (world units squared) hide too little to be
    // worth rasterizing: pipe bands, grate bars, trims.
    static constexpr float MIN_TRIANGLE_AREA = 0.5f;

    // One mesh's occluder triangles: positions only, duplicates merged.
    struct Mesh
    {
        struct Range { irr::u32 first, count, buffer; };   // indices of one mesh buffer

        std::vector<float>    x, y, z;      // world space, padded to a multiple of 4
        std::vector<irr::u32> indices;
        std::vector<Range>    ranges;
        irr::core::aabbox3df  box;
    };

    // Appends a buffer's triangles. Positions must already be in world space.
    static void addTriangles(Mesh& mesh, irr::u32 bufferIndex,
                             const irr::core::vector3df* positions, irr::u32 vertexCount,
                             const irr::u16* indices, irr::u32 indexCount);
    // Call once after the last addTriangles().
    static void finishMesh(Mesh& mesh);

    // view: world -> view matrix (left-handed, z forward). tanX/tanY: half extents
    // of the view at z = 1.
    void begin(const irr::core::matrix4& view, float tanX, float tanY, float nearPlane);
    // Draws the ranges for which buffers[range.buffer] is nonzero.
    void draw(const Mesh& mesh, const std::vector<char>& buffers);
    void end();

    // True when every pixel the box could touch is behind an occluder.
    bool isOccluded(const irr::core::aabbox3df& worldBox) const;

    irr::u32 trianglesDrawn() const { return m_triangles; }

private:
    struct Vert { float x, y, iz; };        // pixels, 1 / view z

    void triangle(const Vert& a, const Vert& b, const Vert& c);
    void clippedTriangle(const irr::core::vector3df v[3]);
    bool boxOutsideView(const irr::core::aabbox3df& box) const;
    Vert project(const irr::core::vector3df& v) const;

    float m_view[16] = {};
    float m_tanX = 1.0f, m_tanY = 1.0f, m_near = 0.1f;
    float m_scaleX = 0.0f, m_scaleY = 0.0f;
    irr::u32 m_triangles = 0;

    std::vector<float> m_depth;             // 1 / view z; 0 = nothing there
    std::vector<float> m_tileMin;           // smallest (farthest) value per tile
    std::vector<float> m_vx, m_vy, m_vz;    // view space scratch
    std::vector<Vert>  m_projected;
};
