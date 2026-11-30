#pragma once

#include <array>
#include <string>
#include <vector>

#include <irrlicht.h>

#include "Engine/Types.h"
#include "Engine/Physics/Constraints/ConstraintTypes.h"

class SceneInteractionManager;

// The first free "<stem>_N" name (N from 2), or 'base' itself if nothing has it
// yet. "crate_3" counts up from "crate", not "crate_3_2".
std::string editorUniqueEntityName(const std::string& base);

// ---------------------------------------------------------------------------
// ConstraintTool — the tool gun, in the editor (plan section 6.2).
//
// Shift+C (or the toolbar) toggles it. Shift+Click a surface, Shift+Click a
// second one: a constraint.ent is spawned and its ConstraintComponent filled by
// the same click rules the tool gun uses (deriveFromClicks), so the result is
// exactly what the tool gun would have made — only authored, saved with the
// level, and editable in the inspector.
//
//   Pivot types       the marker is placed at, and rotated to, the joint frame
//   Two-point types   each end's anchor is stored in that body's scaled-local
//                     space; the marker sits at the midpoint as an icon
//
// A click on a brush, a static prop or an entity with no Physics component is
// a WORLD end. Esc forgets a pending first click; a second Esc leaves the tool.
//
// Also runs one-shot "Re-pick on surface" clicks for the inspector: the next
// Shift+Click rewrites one end's body name and anchor of an existing
// constraint entity.
//
// Owned by SceneInteractionManager like BrushTool. Mutually exclusive with the
// brush tool and the painters. Mouse input: the getMousePressOnce + Shift path
// that link picking uses — never ImGui item activity (an ImGui MoveId is held
// for the whole press; see EditorViewport::acceptsSceneInput).
// ---------------------------------------------------------------------------
class ConstraintTool
{
public:
	void init(SceneInteractionManager* owner);

	bool isActive() const { return m_active; }
	void setActive(bool active);

	// The inspector's [Re-pick on surface]: end 0 = A, 1 = B.
	void beginRepick(entityid constraintEntity, int end);
	bool isRepicking() const { return m_repickHost < _entity_null_value; }
	bool isRepicking(entityid constraintEntity, int end) const
	{
		return m_repickHost == constraintEntity && m_repickEnd == end;
	}
	void cancelRepick() { m_repickHost = _entity_null_value; }

	// True while this tool owns Shift+Click in the viewport.
	bool wantsClicks() const { return m_active || isRepicking(); }

	// Esc: forget a pending click, then leave the tool. True if consumed.
	bool handleEscape();

	void update(float dt); // clicks; every editor tick
	void draw();           // ghost preview; UI time (overlay lines are same-frame)
	void drawPanel();      // ImGui: type, settings, status, rename prompt

	// View > Show constraints: every constraint's gizmo, not just the selected.
	bool showAll = false;

	// Spawns constraint.ent at 'marker' and fills its component once the spawn
	// queue has run (spawnEntity is deferred). Shared with Tools > Chain
	// Bodies. 'params' has the tool gun's semantics. Returns the reserved id,
	// or _entity_null_value.
	entityid spawnConstraint(const std::string& name, const ConstraintDesc& params,
	                         const std::string& attachA, const std::string& attachB,
	                         const std::array<float, 3>& anchorA, const std::array<float, 3>& anchorB,
	                         int initialDrive, const irr::core::vector3df& markerPos,
	                         const irr::core::vector3df& markerEuler, bool selectWhenDone);

	// A name no entity has and no queued spawn will take.
	std::string uniqueName(const std::string& base) const;

	// Paste remap (plan 5.5): once these just-pasted entities exist, any body
	// named by a constraint pasted WITH it is renamed to a unique name and the
	// pasted constraints' attachA/B and OnBreak lists are rewritten to match —
	// inside the pasted set only. "Copy a plank and its rope, paste ten times"
	// then gives ten ropes each holding its own plank.
	void remapPasted(const std::vector<entityid>& pastedIds);

private:
	struct Hit
	{
		bool                 valid  = false;
		entityid             id     = _entity_null_value; // entity hit, or null for world geometry
		bool                 body   = false;              // that entity has a Physics component
		std::string          name;
		irr::core::vector3df point;
		irr::core::vector3df normal = irr::core::vector3df(0.0f, 1.0f, 0.0f);
	};

	bool pick(Hit& out) const;
	void onClick(const Hit& hit);
	void accept(const Hit& hit);   // after the unique-name prompt
	void create(const Hit& a, const Hit& b);
	void applyRepick(const Hit& hit);
	void fillSpawned();            // finishes a create once the spawn queue ran

	void notify(const std::string& text, int level); // 0 info, 1 warning, 2 error

	SceneInteractionManager* m_owner = nullptr;

	bool m_active   = false;
	int  m_type     = CT_ROPE;
	ConstraintDesc m_settings[CT_COUNT];
	bool m_settingsInit = false;

	bool m_hasFirst = false;
	Hit  m_first;

	entityid m_repickHost = _entity_null_value;
	int      m_repickEnd  = 0;

	// Unique-name prompt (plan 6.2): the clicked body's name is shared.
	bool        m_renamePending = false;
	bool        m_renameOpenNow = false;
	Hit         m_renameHit;
	std::string m_renameTo;

	// Creates waiting for their spawn to land (spawnEntity is queued).
	struct PendingFill
	{
		entityid             id     = _entity_null_value;
		std::string          name;
		ConstraintDesc       params;
		std::string          attachA, attachB;
		std::array<float, 3> anchorA = { { 0.0f, 0.0f, 0.0f } };
		std::array<float, 3> anchorB = { { 0.0f, 0.0f, 0.0f } };
		int                  initialDrive = 0;
		bool                 select = false;
		int                  ticks  = 0;
	};
	std::vector<PendingFill> m_pending;

	std::vector<entityid> m_pasted;
	int                   m_pastedTicks = 0;
	void applyPasteRemap();

	std::string m_status;
	int         m_statusLevel = 0;
};
