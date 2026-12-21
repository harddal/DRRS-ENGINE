#include "SignSystem.h"

#include <algorithm>
#include <cmath>

#include <spdlog/spdlog.h>

#include "Engine/Renderer/BitmapFont.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/SignTextMesh.h"

using namespace anax;
using namespace irr;
using namespace irr::core;
using namespace irr::scene;
using namespace irr::video;

namespace
{
	// Component access by axis index. A switch rather than (&v.X)[i]: the
	// pointer trick reads past a named member and the compiler is entitled to
	// assume that never happens.
	float axisOf(const vector3df& v, int axis)
	{
		return axis == 0 ? v.X : (axis == 1 ? v.Y : v.Z);
	}

	void setAxis(vector3df& v, int axis, float value)
	{
		if      (axis == 0) v.X = value;
		else if (axis == 1) v.Y = value;
		else                v.Z = value;
	}

	// Guards the divides that undo the parent's scale. A zero scale is a
	// degenerate entity, not something to crash on.
	float safeScale(float s)
	{
		return (s > 0.0001f || s < -0.0001f) ? s : 1.0f;
	}

	// The board, as the entity's own local space sees it.
	//
	// Not simply the mesh's bounding box: RenderSystem gives the mesh node a
	// local offset or scale for some mesh kinds (primitives, sprites), and the
	// text hangs off the TRANSFORM node, so the box has to be carried across
	// that. Exact for a prop with an identity mesh-node transform, which is
	// every .glb board; a rotated mesh node would give the axis-aligned bound
	// of a rotated box, and with it a less meaningful "thinnest axis".
	bool boardBox(MeshComponent& mesh, aabbox3df& out)
	{
		IMesh* board = mesh.node ? mesh.node->getMesh() : nullptr;
		if (!board)
			return false;

		out = board->getBoundingBox();
		mesh.node->getRelativeTransformation().transformBoxEx(out);
		return true;
	}

	// Which local axes make up the board's face.
	//
	// The normal is the THINNEST axis of the bounding box, which is what a
	// board is: two big dimensions and one small one. Picking the other two by
	// size would read text sideways on a portrait sign, so the up axis is Y
	// wherever Y is not the normal, and only a board lying flat (a floor
	// plaque) falls back to using Z for up.
	void deriveFace(const aabbox3df& box, int overrideAxis, int& axisU, int& axisV, int& axisN)
	{
		const vector3df ext = box.getExtent();

		axisN = overrideAxis;
		if (axisN < 0 || axisN > 2)
		{
			axisN = 0;
			if (ext.Y < ext.X)                   axisN = 1;
			if (ext.Z < axisOf(ext, axisN))      axisN = 2;
		}

		if (axisN == 1)   // flat plate: X across, Z up the "page"
		{
			axisU = 0;
			axisV = 2;
		}
		else              // upright board: Y is up, the remaining axis reads across
		{
			axisV = 1;
			axisU = (axisN == 0) ? 2 : 0;
		}
	}

	void destroyTextNode(SignComponent& sign)
	{
		if (!sign.textNode)
			return;

		if (RenderManager* rm = RenderManager::Get())
		{
			rm->unregisterNonShadowCaster(sign.textNode);
			rm->sceneManager()->addToDeletionQueue(sign.textNode);
		}
		sign.textNode = nullptr;
	}
}

void SignSystem::onEntityAdded(Entity& entity)
{
	// Nothing is built here on purpose: MeshComponent::node may not exist yet
	// (RenderSystem creates it, and system order is not a contract worth
	// relying on). update() builds it the first frame the mesh is there.
	SignComponent& sign = entity.getComponent<SignComponent>();
	sign.dirty     = true;
	sign.lastScale = vector3df(0, 0, 0);
}

void SignSystem::onEntityRemoved(Entity& entity)
{
	destroyTextNode(entity.getComponent<SignComponent>());
}

void SignSystem::update()
{
	RenderManager* rm = RenderManager::Get();
	if (!rm)
		return;

	auto& entities = getEntities();

	for (auto& entity : entities)
	{
		SignComponent&      sign      = entity.getComponent<SignComponent>();
		MeshComponent&      mesh      = entity.getComponent<MeshComponent>();
		TransformComponent& transform = entity.getComponent<TransformComponent>();

		if (!mesh.node || !transform.node)
			continue;

		aabbox3df box;
		if (!boardBox(mesh, box))
			continue;

		int axisU, axisV, axisN;
		deriveFace(box, sign.faceAxis, axisU, axisV, axisN);

		const vector3df scale = transform.getScale();

		// Two of the Phase 3 features are measured in world metres rather than
		// fractions, so a resize changes the GEOMETRY and not just where it
		// sits: wrapping fits a different number of letters on a line, and the
		// far-face copy moves as the board thickens. Everything else survives a
		// resize untouched, which is the point of the component.
		if ((sign.maxWidth > 0.0f || sign.twoSided) && !scale.equals(sign.buildScale))
			sign.dirty = true;

		// `font` is the FAMILY; bold/italic pick the sheet within it. A family
		// with no italic sheet comes back with syntheticItalic set, and the
		// builder shears the quads instead.
		bool syntheticItalic = false;
		const std::string face = SignTextMesh::resolveFace(
			sign.font, sign.bold, sign.italic, &syntheticItalic);

		const BitmapFont* font = SignTextMesh::font(face);

		// ---- rebuild the glyph mesh -----------------------------------
		if (sign.dirty)
		{
			sign.dirty      = false;
			sign.buildScale = scale;

			SMesh* text = nullptr;
			if (font)
			{
				SignTextMesh::Params params;
				params.axisU       = axisU;
				params.axisV       = axisV;
				params.axisN       = axisN;
				params.faceDir     = sign.flipFace ? -1.0f : 1.0f;
				params.capHeight   = sign.capHeight;
				params.lineSpacing = sign.lineSpacing;
				params.tracking    = sign.tracking;
				params.align       = sign.align;

				// About 12 degrees of lean. Enough to read as italic, little
				// enough that the resampled bitmap edges stay clean -- a real
				// italic sheet is always the better answer and is preferred
				// above, so this is the fallback, not the normal path.
				params.shear = syntheticItalic ? 0.21f : 0.0f;

				// Everything the builder takes is in font pixels, so the
				// metres-per-pixel conversion happens once, here.
				const float k = SignTextMesh::metresPerPixel(*font, sign.capHeight);
				if (k > 0.0f)
				{
					// Wrap width: a fraction of the face's WORLD width, which
					// is the board's local extent times the entity's scale.
					if (sign.maxWidth > 0.0f)
					{
						const float worldW = axisOf(box.getExtent(), axisU)
						                   * fabsf(axisOf(scale, axisU));
						params.wrapPx = sign.maxWidth * worldW / k;
					}

					// And the gap to the far face: across the board, plus the
					// same surface offset again on the other side. Written in
					// world metres and divided by k, because the node's own
					// scale already cancels the parent's.
					if (sign.twoSided)
					{
						const float halfN  = axisOf(box.getExtent(), axisN) * 0.5f;
						const float worldN = halfN * fabsf(axisOf(scale, axisN));
						params.twoSided = true;
						params.backPx   = (2.0f * worldN + 2.0f * sign.surfaceOffset) / k;
					}
				}

				text = SignTextMesh::build(*font, sign.lines, params);
			}

			if (!text)
			{
				destroyTextNode(sign);   // no font, or a blank sign
				continue;
			}

			if (!sign.textNode)
			{
				sign.textNode = rm->sceneManager()->addMeshSceneNode(
					text, transform.node, entity.getComponent<DescriptorComponent>().id);
			}
			else
			{
				sign.textNode->setMesh(text);
			}
			text->drop();   // the node holds it now

			if (!sign.textNode)
				continue;

			// setMesh() re-derives the node's materials from the new buffers,
			// so this has to follow every rebuild, not just the first.
			SMaterial& mat = sign.textNode->getMaterial(0);
			// sign_text.frag is phong_perpixel plus one tint multiply. Falling
			// back to phong_perpixel_masked keeps a sign readable (in white)
			// if the variant ever fails to build, rather than losing the text.
			E_MATERIAL_TYPE signMat = ShaderMaterialManager::get("sign_text");
			if (signMat == EMT_SOLID)
				signMat = ShaderMaterialManager::get("phong_perpixel_masked");
			mat.MaterialType = signMat != EMT_SOLID ? signMat : EMT_TRANSPARENT_ALPHA_CHANNEL_REF;
			mat.setTexture(0, font->texture());
			mat.Lighting = true;

			// phong_perpixel reads metallic out of SpecularColor's ALPHA, which
			// Irrlicht defaults to 255 -- a raw node left alone renders black.
			// Ink is a matte dielectric.
			mat.Shininess = 0.0f;
			mat.SpecularColor.setAlpha(0);

			// Tint, read back by SignTextShaderCallback. DiffuseColor's RGB is
			// inert on this shader (only its ALPHA is used, as uAlpha), which
			// is what makes it a free per-node carrier.
			//
			// Deliberately NOT MaterialTypeParams: sign_text.frag keeps the
			// whole phong prefix, so the base callback still fills all eight
			// slots with UV tiling, fresnel and scroll. A tint in slots 0..2
			// becomes a UV tiling and shreds the glyph atlas.
			//
			// The sign's own ink times the tint stamped from the board's
			// lightmap, so lettering on a dim board does not glow. bakedTint is
			// 1,1,1 until Phase 1b stamps it.
			const SColorf ink = sign.color;
			mat.DiffuseColor = SColor(
				255,
				static_cast<u32>(core::clamp(ink.r * sign.bakedTint.r, 0.0f, 1.0f) * 255.0f),
				static_cast<u32>(core::clamp(ink.g * sign.bakedTint.g, 0.0f, 1.0f) * 255.0f),
				static_cast<u32>(core::clamp(ink.b * sign.bakedTint.b, 0.0f, 1.0f) * 255.0f));

			// The sheet's gutters are 3 px. Repeat would pull a neighbouring
			// glyph in at the quad edges.
			mat.TextureLayer[0].TextureWrapU = ETC_CLAMP_TO_EDGE;
			mat.TextureLayer[0].TextureWrapV = ETC_CLAMP_TO_EDGE;

			// Both sides were drawn through Phase 2, while the face direction
			// was still unconfirmed: a wrong guess there is an invisible sign
			// rather than a visible mistake. The reading direction is now
			// verified in engine, and SignTextMesh winds every quad from the
			// same rule that sets it (front = right-hand normal outward), so
			// culling is correct and halves the fill on lettering that is all
			// edge. Text on the far face comes from twoSided, which emits its
			// own correctly wound copy.
			mat.BackfaceCulling = true;

			// Flat lettering 2 mm in front of the board it would shadow gives
			// acne, not a drop shadow. Decision: sign text never casts.
			rm->registerNonShadowCaster(sign.textNode);

			sign.lastScale = vector3df(0, 0, 0);   // force the placement below
		}

		if (!sign.textNode)
			continue;

		// ---- place it, undoing the parent's scale ----------------------
		if (!scale.equals(sign.lastScale))
		{
			sign.lastScale = scale;

			const vector3df cen  = box.getCenter();
			const vector3df half = box.getExtent() * 0.5f;
			const float     dir  = sign.flipFace ? -1.0f : 1.0f;

			const float sx = safeScale(scale.X);
			const float sy = safeScale(scale.Y);
			const float sz = safeScale(scale.Z);
			const float sN = safeScale(axisOf(scale, axisN));

			// A child's local translation is multiplied by the parent's scale,
			// so each term is divided or not according to what it should do
			// when the board is resized:
			//   * the face plane and the anchor are FRACTIONS of the board, so
			//     they ride the scale and are left alone;
			//   * the surface offset is a fixed 2 mm in world, so it is divided.
			vector3df pos;
			setAxis(pos, axisN, axisOf(cen, axisN) + dir * axisOf(half, axisN)
			                                       + dir * sign.surfaceOffset / sN);
			setAxis(pos, axisU, axisOf(cen, axisU) + sign.anchorU * axisOf(half, axisU));
			setAxis(pos, axisV, axisOf(cen, axisV) + sign.anchorV * axisOf(half, axisV));

			// And the lettering itself is a fixed size in metres, so its scale
			// cancels the parent's component by component. Exact only because
			// SignTextMesh emits the quads on the parent's own axes with no
			// rotation of its own.
			const float k = font ? SignTextMesh::metresPerPixel(*font, sign.capHeight) : 0.0f;

			sign.textNode->setPosition(pos);
			sign.textNode->setScale(vector3df(k / sx, k / sy, k / sz));
			sign.textNode->setRotation(vector3df(0, 0, 0));
		}

		// Hiding the board hides what is written on it.
		bool visible = mesh.node->isVisible();

		// Past the fade distance the lettering is a few pixels of noise, and
		// dropping it is the cheapest saving a sign can make. A hard cutoff:
		// alpha would need the text in a sorted pass, and at the range this
		// triggers the pop is below a pixel. Measured to the BOARD's origin,
		// which is stable regardless of when the child's absolute transform
		// was last refreshed.
		if (visible && sign.fadeDistance > 0.0f)
		{
			if (ICameraSceneNode* cam = rm->sceneManager()->getActiveCamera())
			{
				const float d = sign.fadeDistance;
				visible = (cam->getAbsolutePosition() - transform.node->getAbsolutePosition())
				              .getLengthSQ() <= d * d;
			}
		}

		sign.textNode->setVisible(visible);
	}
}
