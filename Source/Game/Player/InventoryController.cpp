#include "InventoryController.h"

#include <algorithm>
#include <cmath>

#include <IMGUI/imgui.h>
#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Input/InputManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/World/WorldManager.h"

#include "Game/Components.h"
#include "Game/Interface/GameUI.h"
#include "Game/Item/ItemDatabase.h"

using namespace GameUI;

bool g_PlayerInventoryIsDisplaying = false;
bool g_LockPlayerForInput          = false;

namespace
{
	// Drop throw. Lands about a metre and a half ahead: clear of the player's
	// feet, and well inside _player_item_interact_distance of the eye, so what
	// was just dropped can be taken back without stepping forward.
	const float kDropForward = 2.5f;
	const float kDropUp      = 3.0f;

	// KEY_Q is a literal in WeaponController too (last weapon), which goes quiet
	// while this panel is open.
	const int kDropKey  = KEY_Q;
	const int kSkillKey = KEY_K;
}

void InventoryController::init()
{
	m_displayInventory = false;
	m_selected         = NO_SELECTION;
	m_activeCategory.clear();
	m_dragId.clear();
	m_pendingDrops.clear();

	m_skillPanel.setOpen(false);

	g_PlayerInventoryIsDisplaying = false;
	g_LockPlayerForInput          = false;

	loadFonts();

	// The inventory is NOT cleared here. init() runs on every editor->game toggle
	// and on every scene load, and the save sidecar is applied on the frame AFTER
	// the load — wiping it here would throw away what player.sav had just
	// restored. A genuinely new game starts with an empty PlayerInventory anyway.
}

void InventoryController::setInventoryOpen(bool open)
{
	m_displayInventory = open;
	m_dragId.clear();

	// Opening one panel closes the other. They are both modal and both centred,
	// so allowing both would stack two windows the player has to dismiss
	// separately.
	if (open)
		m_skillPanel.setOpen(false);
}

void InventoryController::closePanels()
{
	setInventoryOpen(false);
	m_skillPanel.setOpen(false);

	InputManager::Get()->centerMouse();
}

bool InventoryController::canUseItem(const std::string& id) const
{
	const ItemDef& def = ItemDatabase::Get(id);

	// No definition, or no script: nothing can refuse the use. An item with no
	// onUse at all is still "usable" — that is the right default for a key that
	// a door script only ever tests with has().
	if (!def.valid() || !def.scriptInstance.hook(ScriptHook::CanUse))
		return true;

	return ScriptManager::Get()->executeBool(
		def.scriptInstance, ScriptHook::CanUse, 0, /*fallback=*/true);
}

bool InventoryController::isUsable(const std::string& id) const
{
	const ItemDef& def = ItemDatabase::Get(id);

	// No hook, no use. Consuming a keycard because someone clicked a button
	// would be a way to destroy the key to the next door.
	return def.valid() && def.scriptInstance.hook(ScriptHook::Use) != nullptr;
}

bool InventoryController::useItem(const std::string& id)
{
	if (!isUsable(id))
		return false;

	if (!canUseItem(id))
		return false;

	const ItemDef& def = ItemDatabase::Get(id);

	ScriptManager::Get()->execute(
		def.scriptInstance, ScriptHook::Use, 0);

	m_inventory.remove(id, 1);

	// The selection is an index into a vector that may have just shrunk. Kept
	// while it still names the same item, so using three potions is three presses;
	// cleared otherwise, rather than left on whatever slid into that slot.
	const ItemStack* selected = m_inventory.stackAt(m_selected);
	if (!selected || selected->id != id)
		m_selected = NO_SELECTION;

	return true;
}

bool InventoryController::giveItem(const std::string& id, int count, const std::string& data)
{
	const ItemDef& def = ItemDatabase::Get(id);
	if (!def.valid())
	{
		spdlog::warn("InventoryController::giveItem(): unknown item '{}'", id);
		return false;
	}

	if (count <= 0)
		return false;

	// Auto-use items are consumed on the spot — but only while the use would
	// actually achieve something. A medkit walked over at full health falls
	// through to storage instead of being wasted, which is the rule the old
	// medkit_small.asc hand-rolled inline before there was anywhere to put it.
	if (def.autoUse && isUsable(id))
	{
		int consumed = 0;

		while (consumed < count && canUseItem(id))
		{
			ScriptManager::Get()->execute(
				def.scriptInstance, ScriptHook::Use, 0);

			++consumed;
		}

		count -= consumed;

		if (count <= 0)
			return true;
	}

	return m_inventory.add(id, count, data) > 0;
}

bool InventoryController::dropItem(const std::string& id, int count)
{
	const auto& stacks = m_inventory.stacks();

	for (size_t i = 0; i < stacks.size(); ++i)
	{
		if (stacks[i].id == id)
			return dropStack(i, count);
	}

	return false;
}

bool InventoryController::dropStack(size_t index, int count)
{
	const ItemStack* stack = m_inventory.stackAt(index);
	if (!stack || count <= 0)
		return false;

	const ItemDef& def = ItemDatabase::Get(stack->id);
	if (!def.valid() || !def.droppable)
		return false;

	auto* camera = RenderManager::Get()->sceneManager()->getActiveCamera();
	if (!camera)
		return false;

	using irr::core::vector3df;

	const vector3df eye = camera->getAbsolutePosition();

	// Level with the horizon whatever the pitch: looking at the floor must not
	// drop the item inside the player's own capsule.
	vector3df forward = camera->getTarget() - eye;
	forward.Y = 0.0f;
	if (forward.getLengthSQ() < 1.0e-6f)
		forward.set(0.0f, 0.0f, 1.0f);
	forward.normalize();

	vector3df origin   = eye + forward * 0.7f - vector3df(0.0f, 0.35f, 0.0f);
	vector3df velocity = forward * kDropForward + vector3df(0.0f, kDropUp, 0.0f);

	// Against a wall: start on the near side of it, and just let go. The same
	// test the dynamite throw makes.
	const RaycastResultData hit = RenderManager::Get()->raycastWorldPosition(eye, origin, true);
	if (hit.hit)
	{
		const vector3df back   = eye - hit.point;
		const float     length = back.getLength();

		origin   = (length > 0.35f) ? hit.point + back * (0.3f / length) : eye;
		velocity = vector3df(0.0f, 0.0f, 0.0f);
	}

	PendingDrop drop;
	drop.count    = (std::min)(count, stack->count);
	drop.data     = stack->data;
	drop.velocity = velocity;
	drop.entity   = WorldManager::Get()->spawnEntity(_asset_ent(def.entity), "", false, origin,
		vector3df(0.0f, Engine::Get()->rng()->getFloat(0.0f, 360.0f), 0.0f));

	// The world is out of entity ids. Keep the item rather than lose it.
	if (drop.entity >= _entity_null_value)
	{
		spdlog::warn("InventoryController::dropStack(): no entity id free, '{}' kept", def.id);
		return false;
	}

	const std::string id = stack->id; // 'stack' is gone once removeAt() erases it

	m_inventory.removeAt(index, drop.count);
	m_pendingDrops.emplace_back(drop);

	const ItemStack* selected = m_inventory.stackAt(m_selected);
	if (!selected || selected->id != id)
		m_selected = NO_SELECTION;

	return true;
}

// spawnEntity() is queued to the next world update, so what makes this entity
// the player's particular stack is applied here, once it exists.
void InventoryController::updatePendingDrops()
{
	for (size_t i = m_pendingDrops.size(); i-- > 0; )
	{
		PendingDrop& drop = m_pendingDrops[i];

		// A drop made earlier in this same tick has not been through the queue
		// yet, and looking it up would only log an invalid id.
		if (drop.ticks++ == 0)
			continue;

		auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(drop.entity);

		if (entity.isValid())
		{
			if (entity.hasComponent<ItemComponent>())
				entity.getComponent<ItemComponent>().data = drop.data;

			if (entity.hasComponent<BehaviorComponent>() && entity.getComponent<BehaviorComponent>().behavior)
			{
				for (auto& property : entity.getComponent<BehaviorComponent>().behavior->getProperties())
				{
					if (property.name == "itemCount")
						property.applyFromString(std::to_string(drop.count));
				}
			}

			if (entity.hasComponent<PhysicsComponent>())
			{
				auto& physics = entity.getComponent<PhysicsComponent>();

				if (physics.actor && !physics.kinematic
					&& physics.type != PCT_TRIANGLE && physics.type != PCT_CONVEX)
				{
					physics.actor->setLinearVelocity(physx::PxVec3(drop.velocity.X, drop.velocity.Y, drop.velocity.Z));
				}
			}
		}
		else if (drop.ticks < 10)
		{
			continue;
		}
		else
		{
			spdlog::warn("InventoryController: dropped item entity {} never appeared", drop.entity);
		}

		m_pendingDrops.erase(m_pendingDrops.begin() + i);
	}
}

void InventoryController::update(bool otherUiWantsInput, bool consoleOpen)
{
	updatePendingDrops();

	auto* input = InputManager::Get();

	const bool wasOpen = m_displayInventory;

	// The keys are still POLLED while the console is up, only the result is
	// dropped: getKeyPressOnce keeps its edge state in the static, and skipping
	// the call would let a Tab still held when the console closes read as a
	// fresh press.
	//
	// The key bound in the Controls menu, and Tab as a fixed second one. Bound
	// TO Tab, only one of them may count or the panel would open and close on the
	// same press.
	const auto config = input->getConfiguration();

	static bool boundPressed = false, tabPressed = false;
	const bool  bound = input->getKeyPressOnce(config.key_inventory, &boundPressed, true);
	const bool  tab   = input->getKeyPressOnce(KEY_TAB, &tabPressed, true);

	if ((bound || tab) && !consoleOpen)
	{
		setInventoryOpen(!m_displayInventory);
		input->centerMouse();
	}

	static bool skillPressed = false;
	if (input->getKeyPressOnce(kSkillKey, &skillPressed, true) && !consoleOpen)
	{
		m_skillPanel.toggle();

		if (m_skillPanel.isOpen())
			setInventoryOpen(false);

		input->centerMouse();
	}

	// Panel shortcuts. Here rather than in drawPanel() because these are bindable
	// engine keys, not ImGui ones.
	static bool usePressed = false, dropPressed = false;
	const bool  use  = input->getKeyPressOnce(config.key_use, &usePressed, true);
	const bool  drop = input->getKeyPressOnce(kDropKey, &dropPressed, true);

	if (wasOpen && m_displayInventory && !consoleOpen)
	{
		validateSelection();

		if (const ItemStack* stack = m_inventory.stackAt(m_selected))
		{
			// Copied, not referenced: both calls can erase the stack it lives in.
			const std::string id    = stack->id;
			const int         count = stack->count;

			if (use)
				useItem(id);
			else if (drop)
				dropStack(m_selected, input->isKeyPressed(KEY_LSHIFT, true) ? count : 1);
		}
	}

	// THE ONE WRITER of these three, computed from every contributor. They are
	// level-triggered flags rather than requests, so a second writer setting
	// them from its own state alone would clobber the first every frame — see
	// the note on skillPanel() in the header, and the one on
	// WeaponController::setViewmodelDebug(), which is the bug this centralising
	// actually fixed.
	//
	// A new window that needs the cursor is added to THIS expression. It does
	// not get its own copy of the three lines below.
	//
	// These stay in the fixed-step update rather than moving to updateUI() with
	// the drawing: InputManager::update() is called from inside the same fixed
	// loop, so canProcessInput() has to be set before it, not after.
	//
	// The console is folded in here for the same reason. Engine sets the cursor
	// flag on the frame it opens, but this line ran every tick after it and put
	// the flag straight back to false, so the console never got a pointer. It
	// also handed canProcessInput() back as true partway through each tick,
	// re-arming game input (and mouse-look, on multi-substep frames) under the
	// console's own consoleBlocking.
	const bool anyPanelOpen =
		m_displayInventory || m_skillPanel.isOpen() || otherUiWantsInput || consoleOpen;

	ImGui::GetIO().MouseDrawCursor = anyPanelOpen;
	InputManager::Get()->canProcessInput(!anyPanelOpen);

	g_PlayerInventoryIsDisplaying = anyPanelOpen;
}

// Once per RENDERED frame. See the note in the header on why none of this can
// live in update().
void InventoryController::updateUI()
{
	m_skillPanel.draw(keyName(kSkillKey));

	if (m_displayInventory)
		drawPanel();
}

std::vector<size_t> InventoryController::visibleStacks() const
{
	if (!m_activeCategory.empty())
		return m_inventory.indicesInCategory(m_activeCategory);

	std::vector<size_t> all(m_inventory.stacks().size());
	for (size_t i = 0; i < all.size(); ++i)
		all[i] = i;
	return all;
}

void InventoryController::validateSelection()
{
	const auto visible = visibleStacks();

	if (std::find(visible.begin(), visible.end(), m_selected) == visible.end())
		m_selected = visible.empty() ? NO_SELECTION : visible.front();
}

void InventoryController::drawPanel()
{
	// In 1080p pixels, like everything GameUI draws.
	const float kSlot    = 104.0f, kGap  = 10.0f;
	const int   kColumns = 6,      kRows = 4;
	const float kGridW   = kColumns * kSlot + (kColumns - 1) * kGap;
	const float kGridH   = kRows * kSlot + (kRows - 1) * kGap;

	validateSelection();

	// What was asked for, carried out after endPanel(): using or dropping erases
	// stacks this function is still iterating.
	size_t useIndex  = NO_SELECTION;
	size_t dropIndex = NO_SELECTION;
	int    dropCount = 0;

	const auto config = InputManager::Get()->getConfiguration();

	// It covers the whole screen, which is what makes "drag it off the panel" work.
	const Panel  panel    = beginPanel("##inventory", "INVENTORY", keyName(config.key_inventory));
	ImDrawList*  dl       = panel.dl;
	const float  s        = panel.s;
	const ImVec2 panelMin = panel.min;
	const ImVec2 panelMax = panel.max;
	const float  left     = panel.left;
	const float  right    = panel.right;

	// --- Tabs --------------------------------------------------------------------
	{
		std::vector<std::string> tabs = ItemDatabase::Categories();
		tabs.insert(tabs.begin(), std::string()); // All

		float x = left;

		for (auto& category : tabs)
		{
			const size_t count = category.empty()
				? m_inventory.stacks().size()
				: m_inventory.indicesInCategory(category).size();

			if (tab(panel, x, category.empty() ? "ALL" : upper(category), count, m_activeCategory == category)
				&& m_activeCategory != category)
			{
				m_activeCategory = category;
				validateSelection();
			}
		}
	}

	// --- Grid --------------------------------------------------------------------
	const auto  visible   = visibleStacks();
	const float bodyTop   = panel.bodyTop;
	const float scrollW   = 14.0f * s;
	const float slot      = std::floor(kSlot * s);
	const float gap       = std::floor(kGap * s);
	const float gridRight = left + kGridW * s + scrollW;

	ImGui::SetCursorScreenPos(ImVec2(left, bodyTop));
	ImGui::BeginChild("##grid", ImVec2(kGridW * s + scrollW, kGridH * s), 0, ImGuiWindowFlags_NoNav);
	{
		ImDrawList*  grid   = ImGui::GetWindowDrawList();
		const ImVec2 origin = ImGui::GetCursorScreenPos(); // already scrolled

		const int count = static_cast<int>(visible.size());
		const int rows  = (std::max)(kRows, (count + kColumns - 1) / kColumns);

		for (int i = 0; i < rows * kColumns; ++i)
		{
			const ImVec2 min(origin.x + (i % kColumns) * (slot + gap), origin.y + (i / kColumns) * (slot + gap));
			const ImVec2 max(min.x + slot, min.y + slot);

			if (i >= count)
			{
				grid->AddRectFilled(min, max, kColSlotEmpty, 4.0f * s);
				continue;
			}

			const size_t     index = visible[i];
			const ItemStack& stack = m_inventory.stacks()[index];
			const ItemDef&   def   = ItemDatabase::Get(stack.id);

			ImGui::PushID(static_cast<int>(index));
			ImGui::SetCursorScreenPos(min);
			ImGui::InvisibleButton("##slot", ImVec2(slot, slot));

			const bool hovered  = ImGui::IsItemHovered();
			const bool dragging = !m_dragId.empty() && m_dragIndex == index;

			// Selected on the press, not the release, so it follows a drag.
			if (ImGui::IsItemActivated())
				m_selected = index;

			if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
				useIndex = index;

			if (ImGui::IsItemActive() && m_dragId.empty() && def.droppable
				&& ImGui::IsMouseDragging(ImGuiMouseButton_Left, 8.0f * s))
			{
				m_dragIndex = index;
				m_dragId    = stack.id;
			}
			ImGui::PopID();

			const bool selected = (m_selected == index);

			grid->AddRectFilled(min, max, selected ? kColSlotSel : hovered ? kColSlotHover : kColSlot, 4.0f * s);
			if (selected)
				grid->AddRect(min, max, kColAccent, 4.0f * s, 0, 2.0f * s);

			icon(grid, def.iconTexture, def.name, ImVec2((min.x + max.x) * 0.5f, min.y + slot * 0.42f), 64.0f * s,
			     dragging ? IM_COL32(255, 255, 255, 70) : IM_COL32_WHITE);

			const std::string name   = elide(body(), 14.0f * s, def.name, slot - 10.0f * s);
			const ImVec2      extent = textSize(body(), 14.0f * s, name);
			text(grid, body(), 14.0f * s, ImVec2((min.x + max.x - extent.x) * 0.5f, max.y - extent.y - 6.0f * s),
			     selected || hovered ? kColText : kColTextDim, name);

			if (stack.count > 1)
			{
				const std::string number = std::to_string(stack.count);
				const ImVec2      numExt = textSize(bold(), 16.0f * s, number);
				const ImVec2      tagMin(max.x - numExt.x - 14.0f * s, min.y + 5.0f * s);

				grid->AddRectFilled(tagMin, ImVec2(max.x - 5.0f * s, tagMin.y + numExt.y + 2.0f * s), kColBadge, 3.0f * s);
				text(grid, bold(), 16.0f * s, ImVec2(tagMin.x + 4.5f * s, tagMin.y + 1.0f * s), kColText, number);
			}
		}

		// The slots are placed absolutely; this is what gives the child its
		// content height, and so its scrollbar.
		ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (slot + gap) - gap - 1.0f));
		ImGui::Dummy(ImVec2(1.0f, 1.0f));

		if (count == 0)
		{
			const std::string message = m_inventory.stacks().empty()
				? "You are not carrying anything" : "Nothing in this category";
			const ImVec2 extent = textSize(body(), 20.0f * s, message);
			text(grid, body(), 20.0f * s,
			     ImVec2(left + (kGridW * s - extent.x) * 0.5f, bodyTop + (kGridH * s - extent.y) * 0.5f), kColTextDim, message);
		}
	}
	ImGui::EndChild();

	// --- Detail --------------------------------------------------------------------
	{
		const ImVec2 min(gridRight + 18.0f * s, bodyTop);
		const ImVec2 max(right, bodyTop + kGridH * s);
		const float  pad   = 20.0f * s;
		const float  width = max.x - min.x - pad * 2.0f;

		dl->AddRectFilled(min, max, kColSlotEmpty, 4.0f * s);

		if (const ItemStack* stack = m_inventory.stackAt(m_selected))
		{
			const ItemDef& def = ItemDatabase::Get(stack->id);

			icon(dl, def.iconTexture, def.name, ImVec2((min.x + max.x) * 0.5f, min.y + 76.0f * s), 112.0f * s);

			float y = min.y + 146.0f * s;

			text(dl, bold(), 14.0f * s, ImVec2(min.x + pad, y), kColAccent, upper(def.category));
			y += 18.0f * s;

			text(dl, bold(), 26.0f * s, ImVec2(min.x + pad, y), kColText, def.name, width);
			y += textSize(bold(), 26.0f * s, def.name, width).y + 4.0f * s;

			if (stack->count > 1)
			{
				text(dl, body(), 16.0f * s, ImVec2(min.x + pad, y), kColTextDim, "Carrying " + std::to_string(stack->count));
				y += 24.0f * s;
			}

			if (!def.desc.empty())
				text(dl, body(), 17.0f * s, ImVec2(min.x + pad, y + 2.0f * s), kColTextDim, def.desc, width);

			// Buttons stack up from the bottom. An action the item does not have
			// draws nothing; one that would do nothing RIGHT NOW is greyed, with
			// the reason.
			const float height = 42.0f * s;
			const float rowGap = 10.0f * s;
			float       top    = max.y - pad - height;

			if (def.droppable)
			{
				const bool  several = stack->count > 1;
				const float single  = several ? (width - rowGap) * 0.5f : width;

				if (button(dl, "##drop", "DROP", keyName(kDropKey), ImVec2(min.x + pad, top), ImVec2(single, height), s, false))
				{
					dropIndex = m_selected;
					dropCount = 1;
				}

				if (several && button(dl, "##dropall", "DROP ALL", "", ImVec2(min.x + pad + single + rowGap, top), ImVec2(single, height), s, false))
				{
					dropIndex = m_selected;
					dropCount = stack->count;
				}

				top -= height + rowGap;
			}

			if (isUsable(stack->id))
			{
				const bool usable = canUseItem(stack->id);

				if (button(dl, "##use", "USE", keyName(config.key_use), ImVec2(min.x + pad, top), ImVec2(width, height), s, true, usable))
					useIndex = m_selected;

				if (!usable)
				{
					const std::string reason = "Would have no effect right now";
					const ImVec2      extent = textSize(body(), 15.0f * s, reason);
					text(dl, body(), 15.0f * s, ImVec2(min.x + pad + (width - extent.x) * 0.5f, top - extent.y - 6.0f * s), kColTextFaint, reason);
				}
			}
		}
		else
		{
			const std::string message = "No item selected";
			const ImVec2      extent  = textSize(body(), 18.0f * s, message);
			text(dl, body(), 18.0f * s, ImVec2((min.x + max.x - extent.x) * 0.5f, (min.y + max.y - extent.y) * 0.5f), kColTextFaint, message);
		}
	}

	// --- Footer ----------------------------------------------------------------------
	text(dl, body(), 15.0f * s, ImVec2(left, panelMax.y - 36.0f * s), kColTextFaint,
	     "Double-click to use     Drag off the panel to drop the stack     Shift + " + keyName(kDropKey) + " to drop the stack");

	// --- Drag ------------------------------------------------------------------------
	if (!m_dragId.empty())
	{
		const ItemStack* stack   = m_inventory.stackAt(m_dragIndex);
		const ImVec2     mouse   = ImGui::GetIO().MousePos;
		const bool       outside = mouse.x < panelMin.x || mouse.x > panelMax.x
		                        || mouse.y < panelMin.y || mouse.y > panelMax.y;

		if (!stack || stack->id != m_dragId)
		{
			m_dragId.clear();
		}
		else if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			// Foreground list: the grid is a child window and draws over this one.
			ImDrawList*    top = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
			const ItemDef& def = ItemDatabase::Get(stack->id);

			icon(top, def.iconTexture, def.name, mouse, 72.0f * s, IM_COL32(255, 255, 255, 220));

			if (outside)
			{
				const std::string hint   = stack->count > 1 ? "Drop " + std::to_string(stack->count) : "Drop";
				const ImVec2      extent = textSize(bold(), 18.0f * s, hint);
				text(top, bold(), 18.0f * s, ImVec2(mouse.x - extent.x * 0.5f, mouse.y + 40.0f * s), kColAccent, hint);
			}
		}
		else
		{
			if (outside)
			{
				dropIndex = m_dragIndex;
				dropCount = stack->count;
			}

			m_dragId.clear();
		}
	}

	endPanel();

	if (dropIndex != NO_SELECTION)
	{
		dropStack(dropIndex, dropCount);
	}
	else if (const ItemStack* stack = m_inventory.stackAt(useIndex))
	{
		// Copied: useItem() can erase the stack this string lives in.
		const std::string id = stack->id;
		useItem(id);
	}
}

void InventoryController::destroy()
{
	m_displayInventory            = false;
	g_PlayerInventoryIsDisplaying = false;

	// They name entities of the scene being left.
	m_pendingDrops.clear();
	m_dragId.clear();

	ImGui::GetIO().MouseDrawCursor = false;
	InputManager::Get()->canProcessInput(true);
}
