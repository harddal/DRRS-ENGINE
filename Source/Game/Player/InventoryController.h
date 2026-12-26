#pragma once

#include <string>
#include <vector>

#include "Engine/Types.h"
#include "PlayerInventory.h"
#include "Game/Skill/SkillPanel.h"

// ---------------------------------------------------------------------------
// InventoryController — the inventory screen, and the use and drop paths.
//
// The screen is one overlay: category tabs, a grid of stacks, and a detail pane
// with Use and Drop. The grid is a LAYOUT, not a limit — PlayerInventory has no
// capacity, and the grid scrolls once the visible rows are full.
// ---------------------------------------------------------------------------
class InventoryController
{
public:
	InventoryController() = default;

	void init();

	// Input and state only — NO ImGui. Driven from PlayerController::update(),
	// which is inside Engine's FIXED-TIMESTEP loop and therefore runs zero, one
	// or several times per rendered frame.
	//
	// 'otherUiWantsInput' is any OTHER window that needs the mouse cursor and
	// the player's input lock this frame — currently just the F2 viewmodel
	// tuner. It is passed in rather than read from a sibling because
	// PlayerController owns both and is the only place that can see all the
	// contributors; a window reaching for these flags itself is exactly the bug
	// this parameter exists to close (see WeaponController::setViewmodelDebug).
	//
	// 'consoleOpen' is the drop-down GameConsole. It wants the cursor too, but
	// it is also TYPING: Tab is its completion key and 'k' is a letter, so the
	// panel toggles below must ignore their keys while it is up.
	void update(bool otherUiWantsInput = false, bool consoleOpen = false);

	// All the ImGui drawing, for both panels. Driven from
	// PlayerController::updateUI(), which runs EXACTLY ONCE per rendered frame.
	//
	// This split is not tidiness. Issuing ImGui commands from the fixed-step
	// loop means that on a frame where the accumulator did not reach a step,
	// no window is submitted at all — and an ImGui window that is not submitted
	// for a frame is simply not drawn that frame. That is the panel flicker, and
	// Engine.cpp's own `logicUpdated` flag is the proof the zero-step frame is
	// real and expected. Anything that draws must live here.
	void updateUI();

	void destroy();

	// True while ANY modal player panel is open — the inventory or the skill
	// tree. The HUD and the look controls read this to know the player is not
	// driving, and they do not care which panel it is.
	bool isInventoryDisplaying() const { return m_displayInventory || m_skillPanel.isOpen(); }

	// Closes whichever panel is open. Escape, from GameManager.
	void closePanels();

	// The skill tree panel lives here rather than owning itself because this
	// class already owns the two things both panels need and neither can own
	// twice: ImGui's mouse cursor, and InputManager's canProcessInput() lock.
	// Two panels writing those independently would each clobber the other's
	// state every frame — the flags are level-triggered, not requests.
	SkillPanel& skillPanel() { return m_skillPanel; }

	PlayerInventory&       inventory()       { return m_inventory; }
	const PlayerInventory& inventory() const { return m_inventory; }

	// --- Acquisition ---------------------------------------------------------
	// The single entry point for gaining an item, from a pickup or a script.
	//
	// Honours ItemDef::autoUse: an item flagged for it is consumed on the spot
	// rather than stored — but only if the use SUCCEEDS. A medkit walked over at
	// full health reports that it would do nothing and is stored instead, which
	// is the rule medkit_small.asc already hand-rolled for itself.
	//
	// Returns true if the item was taken at all (used or stored).
	bool giveItem(const std::string& id, int count = 1, const std::string& data = std::string());

	// Runs the item's onUse script hook and consumes one on success.
	//
	// An item with NO onUse hook cannot be used at all — it is not "trivially
	// used". A keycard has no script, and consuming one because the player
	// clicked a button would let them destroy the key to the next door.
	// Returns false when there is no hook, or when canUse reports the use would
	// do nothing.
	bool useItem(const std::string& id);

	// Whether a Use button should exist for this item at all. False for anything
	// with no onUse hook — keys, and inert upgrade tokens read by other scripts.
	bool isUsable(const std::string& id) const;

	// --- Dropping --------------------------------------------------------------
	// Tosses up to 'count' out of one stack into the world, as ONE entity that
	// hands the same number (and the stack's 'data') back when picked up.
	// Returns false, with nothing removed, when the item has no world entity
	// (ItemDef::droppable) or there is no camera to drop it in front of.
	bool dropStack(size_t index, int count = 1);

	// By id, for the console. Drops from the first stack carrying it.
	bool dropItem(const std::string& id, int count = 1);

	// Convenience for scripts. Both resolve through PlayerInventory.
	bool hasItem(const std::string& id) const  { return m_inventory.has(id); }
	int  itemCount(const std::string& id) const { return m_inventory.count(id); }

	bool removeItem(const std::string& id, int count = 1) { return m_inventory.remove(id, count) > 0; }

private:
	static const size_t NO_SELECTION = static_cast<size_t>(-1);

	PlayerInventory m_inventory;
	SkillPanel      m_skillPanel;

	bool m_displayInventory = false;

	// Index into PlayerInventory::stacks(), or NO_SELECTION. Re-validated every
	// frame: using the last of a stack erases it, and a stale index would then
	// read the wrong item or run off the end.
	size_t m_selected = NO_SELECTION;

	// Which tab is open, by category string rather than by index — the tab set
	// is rebuilt from the database each frame, and an index would silently point
	// at a different category if the set ever changed. Empty is the All tab.
	std::string m_activeCategory;

	// The stack being dragged, and the id it had when the drag began: a script
	// can take items away mid-drag, and the index would then name another one.
	size_t      m_dragIndex = NO_SELECTION;
	std::string m_dragId;

	// A dropped item whose entity is still in WorldManager's spawn queue. Its
	// count, data and throw can only be applied once the entity exists.
	struct PendingDrop
	{
		entityid             entity = 0;
		int                  count  = 1;
		std::string          data;
		irr::core::vector3df velocity;
		int                  ticks  = 0;
	};
	std::vector<PendingDrop> m_pendingDrops;

	void updatePendingDrops();

	void setInventoryOpen(bool open);

	// Stacks shown on the open tab, as indices into stacks().
	std::vector<size_t> visibleStacks() const;

	// Drops a stale selection and falls back to the first visible stack.
	void validateSelection();

	void drawPanel();

	// The "would this do anything?" gate. Calls the item's canUse hook if it has
	// one; items without the hook are always usable.
	bool canUseItem(const std::string& id) const;
};

extern bool g_PlayerInventoryIsDisplaying, g_LockPlayerForInput;
