#pragma once

#include <string>
#include <vector>

#include <anax/anax.hpp>
#include <irrlicht.h>

#include "cereal/cereal.hpp"
#include "cereal/types/string.hpp"
#include "cereal/types/vector.hpp"

// Readable world text, generated from a font sheet onto any blank board mesh.
//
// The point is that a sign needs no authored model: drop the entity, scale the
// board to whatever size the space wants, and type. The text is built as glyph
// quads in a child scene node rather than composited into a per-sign texture,
// so one shared atlas per font face serves every sign in the game and the mesh
// needs no known UV layout for "the writable face".
//
// WHERE THE TEXT GOES. The face is derived from the mesh's own bounding box:
// the thinnest axis is the normal, the other two are the text plane. That makes
// the component work on any plank, plate, board or shield without per-mesh
// setup. `faceAxis` overrides it for an odd mesh (a cube, a scroll).
//
// SCALE. `capHeight` is in METRES and is deliberately independent of the
// entity's scale, while `anchorU`/`anchorV` are FRACTIONS of the face. Resizing
// the board therefore keeps the text where it was put without resizing it,
// which is what a person expects when they drag the scale gizmo. SignSystem
// does the arithmetic that makes that true; see its .cpp.
//
// See "To Do Lists/dynamic_sign_system_plan.md" for the phasing. Fields the
// current phase does not honour yet are grouped at the bottom and marked: they
// are declared now so the file format does not churn, and cereal's optional
// loads mean an .ent written today still opens once they go live.
struct SignComponent : anax::Component
{
	// One entry per line. A vector rather than one string with '\n' because
	// cereal's XML archive normalises whitespace in text nodes, which would
	// quietly eat the line breaks; DialogComponent::data stores free text the
	// same way for the same reason.
	std::vector<std::string> lines;

	// Sheet stem under content/texture/font/ (so "roboto" -> roboto.json).
	std::string font = "roboto";

	// Cap height in METRES. Independent of the entity's scale.
	float capHeight = 0.06f;

	// Multiples of the sheet's own lineHeight.
	float lineSpacing = 1.15f;

	// Extra advance between glyphs, as a fraction of capHeight. Negative tightens.
	float tracking = 0.0f;

	// 0 left, 1 centre, 2 right. Only affects lines relative to each other.
	int align = 1;

	// Where the text block's centre sits on the face, as a fraction of the face
	// half-extent: 0 is the middle, -1/+1 the edges. A fraction rather than
	// metres so the text stays put when the board is re-scaled.
	float anchorU = 0.0f;
	float anchorV = 0.0f;

	// Metres the text floats proud of the face, to keep it out of the board's
	// own depth. Scale-compensated, so it stays 2 mm on a 10 m billboard.
	float surfaceOffset = 0.002f;

	// -1 = auto (thinnest bounding-box axis), else 0/1/2 for X/Y/Z.
	int faceAxis = -1;

	// Which of the two faces the text lands on. A blank board is symmetric, so
	// there is no way to guess the "front" from the mesh alone.
	bool flipFace = false;

	// Resolved to a real baked face: `font` names the FAMILY and these pick
	// the sheet, so "roboto" + bold reads roboto_bold.json. A family with no
	// italic sheet gets a synthetic shear instead; a family with no bold sheet
	// gets regular, because faking weight on a bitmap looks like a fault.
	bool bold   = false;
	bool italic = false;

	// Colour of the lettering. The font sheet is WHITE with the glyph shape in
	// alpha, so this is the only thing that colours text. Carried to the shader
	// in the RGB of SMaterial::DiffuseColor and multiplied into albedo by
	// sign_text.frag: phong_perpixel takes albedo from the texture alone and
	// reads only the ALPHA of the diffuse colour, which leaves the RGB free and
	// is why a variant exists rather than a tweak to the base shader.
	//
	// NOT MaterialTypeParams: sign_text.frag keeps phong's whole prefix, so the
	// base shader callback still fills all eight slots (UV tiling, fresnel,
	// scroll). See feedback_materialtypeparams_all_taken.
	irr::video::SColorf color = irr::video::SColorf(0.10f, 0.08f, 0.07f);

	// Phase 1b: stamped from the board's lightmap when the scene is baked, then
	// multiplied into the text so it does not float unlit in a baked room.
	// Serialized because the CPU-side lightmap does not survive a scene load.
	irr::video::SColorf bakedTint = irr::video::SColorf(1.0f, 1.0f, 1.0f);

	// Mirrored copy of the same text on the far face, so a hanging sign reads
	// from both sides. Doubles the glyph count.
	bool twoSided = false;

	// Word-wrap width as a fraction of the face's width; 0 = never wrap.
	//
	// The one place the board's scale DOES reach the text: letters keep their
	// size on a wider board (that is the whole component), but more of them fit
	// on a line, so a resize reflows. SignSystem rebuilds on a scale change
	// while this is non-zero.
	float maxWidth = 0.9f;

	// Hide the text past this many metres; 0 = never. Small lettering is a few
	// pixels of noise at range, and it is the cheapest thing a sign can skip.
	float fadeDistance = 0.0f;

	// --- Runtime, not serialized ----------------------------------------

	irr::scene::IMeshSceneNode* textNode = nullptr;

	// Set by anything that changes the look; SignSystem rebuilds and clears it.
	bool dirty = true;

	// Phase 1b: so the lightmap is sampled once per bake, not once per frame.
	bool tintStamped = false;

	// Last entity scale the node's compensation was computed for. Zero forces
	// the first update to place the node. TransformSystem re-applies position
	// and rotation every frame but NOT scale, so polling this is what catches
	// an editor or script resize.
	irr::core::vector3df lastScale = irr::core::vector3df(0, 0, 0);

	// And the scale the GEOMETRY was built for, which wrapping and the
	// two-sided offset both depend on. Deliberately not lastScale: a rebuild
	// zeroes that one to force a re-placement, so testing it to decide whether
	// to rebuild would make every rebuild ask for another one.
	irr::core::vector3df buildScale = irr::core::vector3df(0, 0, 0);

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(lines));

		// Each group optional on load, so a sign authored before a field
		// existed still opens. Saving always writes them all. Same pattern as
		// MeshComponent and TweenComponent.
		try { archive(CEREAL_NVP(font));                                              } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(capHeight), CEREAL_NVP(lineSpacing), CEREAL_NVP(tracking)); } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(align), CEREAL_NVP(anchorU), CEREAL_NVP(anchorV));    } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(surfaceOffset), CEREAL_NVP(faceAxis), CEREAL_NVP(flipFace)); } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(bold), CEREAL_NVP(italic));                           } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(color.r), CEREAL_NVP(color.g), CEREAL_NVP(color.b));   } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(bakedTint.r), CEREAL_NVP(bakedTint.g), CEREAL_NVP(bakedTint.b)); } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(twoSided), CEREAL_NVP(maxWidth), CEREAL_NVP(fadeDistance)); } catch (cereal::Exception&) {}
	}
};
