#include "SkillPanel.h"

#include <algorithm>
#include <cctype>   // toupper
#include <cmath>
#include <cstdio>   // snprintf

#include <IMGUI/imgui.h>

#include "Game/Interface/GameUI.h"
#include "Game/Player/PlayerController.h"
#include "Game/Player/WeaponController.h"
#include "Game/Skill/SkillSystem.h"

using namespace GameUI;

namespace
{
	// Ids and refusal reasons are written lower case; on screen they are prose.
	std::string sentence(std::string str)
	{
		for (auto& c : str)
			if (c == '_')
				c = ' ';
		if (!str.empty())
			str[0] = static_cast<char>(toupper(static_cast<unsigned char>(str[0])));
		return str;
	}

	// "+8% per rank" / "+2 per rank". Always written with the sign it has, and
	// a positive value always reads as an improvement — that is the WEAPON_STAT
	// sense convention, which holds even for the inverted stats because
	// statInv() is what applies them. A "+10% fire rate" row on a member that is
	// really a cooldown genuinely does shorten the cooldown.
	std::string describeRow(const SkillDef& def, WeaponController* weapons)
	{
		char buf[192];

		if (def.effect == SEFF_UNLOCK)
		{
			const char* what = nullptr;

			// An unlock always names a specific target weapon, so the bit can be
			// resolved to the weapon's own name for it rather than printed as an
			// index nobody can read.
			if (weapons)
			{
				if (PlayerWeapon* weapon = weapons->weapon(def.target))
					what = weapon->unlockName(def.unlockBit);
			}

			snprintf(buf, sizeof(buf), "Unlocks: %s", what ? what : "a capability");
			return buf;
		}

		if (def.op == SOP_MUL)
			snprintf(buf, sizeof(buf), "%s  %+.0f%% per rank",
			         sentence(weaponStatName(def.stat)).c_str(), def.valuePerRank * 100.0f);
		else
			snprintf(buf, sizeof(buf), "%s  %+.4g per rank",
			         sentence(weaponStatName(def.stat)).c_str(), def.valuePerRank);

		return buf;
	}

	// "Splash radius  +24%". The resolved bonus from EVERY skill on this stat, not
	// just this row's. With no bonus yet it is a zero in the row's own unit.
	std::string describeBonus(const SkillDef& def, float mul, float add)
	{
		const float percent = (mul - 1.0f) * 100.0f;
		const bool  hasMul  = percent > 0.05f || percent < -0.05f;
		const bool  hasAdd  = add > 0.001f || add < -0.001f;

		std::string out = sentence(weaponStatName(def.stat));
		char buf[32];

		if (hasMul || (!hasAdd && def.op == SOP_MUL))
		{
			snprintf(buf, sizeof(buf), "  %+.0f%%", hasMul ? percent : 0.0f);
			out += buf;
		}

		if (hasAdd || (!hasMul && def.op != SOP_MUL))
		{
			snprintf(buf, sizeof(buf), "  %+.4g", hasAdd ? add : 0.0f);
			out += buf;
		}

		return out;
	}
}

// ---------------------------------------------------------------------------
// The backend-neutral half. Nothing below this line until draw() knows what
// ImGui is, and that is on purpose — see the note in the header.
// ---------------------------------------------------------------------------

void SkillPanel::buildView(std::vector<SkillTreeView>& out, bool showEmptyTrees)
{
	out.clear();

	SkillSystem*     skills = SkillSystem::Get();
	const SkillDef*  defs   = SkillSystem::defs();
	const int        count  = SkillSystem::defCount();

	WeaponController* weapons =
		g_PlayerController ? g_PlayerController->weaponController() : nullptr;

	const PLAYER_WEAPON held = weapons ? weapons->currentWeaponType() : WEAP_NONE;

	for (int t = STREE_NONE + 1; t < STREE_COUNT; ++t)
	{
		const SKILL_TREE tree = static_cast<SKILL_TREE>(t);

		// An assigned-but-empty tree is never shown, not even by the testing
		// toggle. Eight of the ten are empty by design and they would be eight
		// blank columns.
		bool hasRows = false;
		for (int i = 0; i < count && !hasRows; ++i)
			hasRows = (defs[i].tree == tree);

		if (!hasRows)
			continue;

		// Which weapon's resolved numbers this column reads. The held weapon
		// wins so the readouts follow what is in the player's hands; otherwise
		// the first one they own in this tree; otherwise — only reachable with
		// the testing toggle on — whichever weapon is assigned to it at all.
		PLAYER_WEAPON anyInTree  = WEAP_NONE;
		PLAYER_WEAPON firstOwned = WEAP_NONE;
		bool          heldInTree = false;

		for (int w = WEAP_NONE + 1; w < WEAP_COUNT; ++w)
		{
			const PLAYER_WEAPON type = static_cast<PLAYER_WEAPON>(w);

			if (weaponSkillTree(type) != tree)
				continue;

			if (anyInTree == WEAP_NONE)
				anyInTree = type;

			if (!weapons || !weapons->hasWeapon(type))
				continue;

			if (firstOwned == WEAP_NONE)
				firstOwned = type;

			if (type == held)
				heldInTree = true;
		}

		const bool ownsOne = (firstOwned != WEAP_NONE);

		if (!ownsOne && !showEmptyTrees)
			continue;

		SkillTreeView view;
		view.tree           = tree;
		view.name           = skillTreeName(tree);
		view.representative = heldInTree ? held : (ownsOne ? firstOwned : anyInTree);
		view.spent          = skills->spentInTree(tree);

		if (view.representative != WEAP_NONE)
			view.representativeName = weaponDisplayName(view.representative);

		// Tiers, in table order of first appearance rather than sorted: the
		// table is authored top to bottom and a tree that ever skips a tier
		// number should still read in the order it was written.
		for (int i = 0; i < count; ++i)
		{
			if (defs[i].tree != tree)
				continue;

			const int tier = defs[i].tier;

			auto existing = std::find_if(view.tiers.begin(), view.tiers.end(),
				[tier](const SkillTierView& v) { return v.tier == tier; });

			if (existing == view.tiers.end())
			{
				SkillTierView tv;
				tv.tier           = tier;
				tv.pointsRequired = SkillSystem::tierRequirement(tier);
				tv.open           = (view.spent >= tv.pointsRequired);

				view.tiers.push_back(tv);
				existing = view.tiers.end() - 1;
			}

			// Rows sharing an id are ONE node. Skip a row whose id is already
			// present in this tier — its effects are collected below.
			const std::string id = defs[i].id;

			if (std::find_if(existing->nodes.begin(), existing->nodes.end(),
					[&id](const SkillNodeView& n) { return n.id == id; }) != existing->nodes.end())
				continue;

			SkillNodeView node;
			node.id          = id;
			node.name        = defs[i].name ? defs[i].name : id;
			node.description = defs[i].description ? defs[i].description : "";
			node.rank        = skills->rank(id.c_str());
			node.maxRank     = defs[i].maxRank;
			node.cost        = defs[i].costPerRank;
			node.owned       = node.rank > 0;
			node.maxed       = node.rank >= node.maxRank;
			node.buyable     = skills->canBuy(id.c_str(), &node.blockedReason);

			// Every row carrying this id, so a skill that both unlocks something
			// and buffs a stat describes both halves.
			for (int j = 0; j < count; ++j)
			{
				if (defs[j].tree != tree || id != defs[j].id)
					continue;

				node.effects.push_back(describeRow(defs[j], weapons));

				if (defs[j].effect == SEFF_UNLOCK)
				{
					node.isUnlock = true;
					continue;
				}

				// What this stat is doing RIGHT NOW, read off the same resolved
				// cache the weapon reads. A row targeted at one weapon is shown
				// against that weapon; an untargeted row against the column's
				// representative.
				const PLAYER_WEAPON subject =
					(defs[j].target == WEAP_COUNT) ? view.representative : defs[j].target;

				if (subject == WEAP_NONE)
					continue;

				const std::string line = describeBonus(defs[j],
					skills->statMul(subject, defs[j].stat), skills->statAdd(subject, defs[j].stat));

				if (!node.currentEffect.empty())
					node.currentEffect += "\n";

				node.currentEffect += line;
			}

			existing->nodes.push_back(node);
		}

		out.push_back(std::move(view));
	}
}

// ---------------------------------------------------------------------------
// The drawing half, on GameUI. No decisions down here, only drawing.
// ---------------------------------------------------------------------------

namespace
{
	std::string points(int n)
	{
		return std::to_string(n) + (n == 1 ? " POINT" : " POINTS");
	}

	// Rank pips, or a diamond for an unlock: a capability is a one-time thing and
	// a rank track would misdescribe it. y is the vertical centre.
	void drawProgress(ImDrawList* dl, const SkillNodeView& node, float x, float y, float s)
	{
		if (node.isUnlock)
		{
			const float  r = 8.0f * s;
			const ImVec2 top(x + r, y - r), side(x + r * 2.0f, y), bottom(x + r, y + r), start(x, y);

			if (node.owned)
				dl->AddQuadFilled(top, side, bottom, start, kColAccent);
			else
				dl->AddQuad(top, side, bottom, start, kColTextFaint, 1.5f * s);

			const ImVec2 extent = textSize(bold(), 14.0f * s, "ABILITY");
			text(dl, bold(), 14.0f * s, ImVec2(x + r * 2.0f + 8.0f * s, y - extent.y * 0.5f), kColTextDim, "ABILITY");
			return;
		}

		const float w = 26.0f * s, h = 6.0f * s, gap = 5.0f * s;

		for (int i = 0; i < node.maxRank; ++i)
		{
			const ImVec2 from(x + i * (w + gap), y - h * 0.5f);
			dl->AddRectFilled(from, ImVec2(from.x + w, from.y + h), i < node.rank ? kColAccent : kColSlotHover, 1.5f * s);
		}
	}

	void drawCard(ImDrawList* dl, const SkillNodeView& node, bool tierOpen, bool selected, bool hovered,
	              ImVec2 from, ImVec2 to, float s)
	{
		const float round = 4.0f * s;
		const float left  = from.x + 18.0f * s;
		const float right = to.x - 16.0f * s;

		dl->AddRectFilled(from, to, selected ? kColSlotSel : hovered ? kColSlotHover : tierOpen ? kColSlot : kColSlotEmpty, round);
		if (node.owned)
			dl->AddRectFilled(from, ImVec2(from.x + 4.0f * s, to.y), kColAccent, round, ImDrawFlags_RoundCornersLeft);
		if (selected)
			dl->AddRect(from, to, kColAccent, round, 0, 2.0f * s);

		const ImU32 lineColor = (tierOpen || selected) ? kColTextDim : kColTextFaint; // faint is lost on the selection tint
		const ImU32 nameColor = (node.owned || node.buyable) ? kColText : lineColor;

		text(dl, bold(), 20.0f * s, ImVec2(left, from.y + 11.0f * s), nameColor,
		     elide(bold(), 20.0f * s, node.name, right - left));

		// Two lines fit; the detail pane has them all.
		for (size_t i = 0; i < node.effects.size() && i < 2; ++i)
			text(dl, body(), 15.0f * s, ImVec2(left, from.y + (37.0f + 17.0f * i) * s), lineColor,
			     elide(body(), 15.0f * s, node.effects[i], right - left));

		const float y = to.y - 20.0f * s;
		drawProgress(dl, node, left, y, s);

		const std::string status = node.maxed ? (node.isUnlock ? "UNLOCKED" : "MAXED") : points(node.cost);
		const ImVec2      extent = textSize(bold(), 15.0f * s, status);
		text(dl, bold(), 15.0f * s, ImVec2(right - extent.x, y - extent.y * 0.5f),
		     (node.maxed || node.buyable) ? kColAccent : kColTextFaint, status);
	}

	// The pane beside the tree. True when its button was clicked.
	bool drawDetail(ImDrawList* dl, const SkillTreeView& tree, const SkillTierView& tier, const SkillNodeView& node,
	                ImVec2 from, ImVec2 to, float s)
	{
		const float pad   = 20.0f * s;
		const float x     = from.x + pad;
		const float width = to.x - from.x - pad * 2.0f;
		float       y     = from.y + pad;

		text(dl, bold(), 14.0f * s, ImVec2(x, y), kColAccent, upper(tree.name) + "   TIER " + std::to_string(tier.tier));
		y += 18.0f * s;

		text(dl, bold(), 26.0f * s, ImVec2(x, y), kColText, node.name, width);
		y += textSize(bold(), 26.0f * s, node.name, width).y + 14.0f * s;

		drawProgress(dl, node, x, y, s);
		if (!node.isUnlock)
		{
			const std::string rank   = "RANK " + std::to_string(node.rank) + " / " + std::to_string(node.maxRank);
			const ImVec2      extent = textSize(bold(), 14.0f * s, rank);
			text(dl, bold(), 14.0f * s, ImVec2(x + width - extent.x, y - extent.y * 0.5f), kColTextDim, rank);
		}
		y += 18.0f * s;

		if (!node.description.empty())
		{
			text(dl, body(), 17.0f * s, ImVec2(x, y), kColTextDim, node.description, width);
			y += textSize(body(), 17.0f * s, node.description, width).y + 14.0f * s;
		}

		dl->AddLine(ImVec2(x, y), ImVec2(x + width, y), kColLine);
		y += 12.0f * s;

		for (auto& line : node.effects)
		{
			text(dl, body(), 17.0f * s, ImVec2(x, y), kColText, line, width);
			y += textSize(body(), 17.0f * s, line, width).y + 4.0f * s;
		}

		if (!node.currentEffect.empty())
		{
			y += 10.0f * s;
			text(dl, bold(), 14.0f * s, ImVec2(x, y), kColAccent, "NOW");
			y += 18.0f * s;
			text(dl, body(), 16.0f * s, ImVec2(x, y), kColTextDim, node.currentEffect, width);
		}

		const float height = 42.0f * s;
		const float top    = to.y - pad - height;

		if (node.maxed)
		{
			const std::string done   = node.isUnlock ? "UNLOCKED" : "FULLY UPGRADED";
			const ImVec2      extent = textSize(bold(), 18.0f * s, done);
			text(dl, bold(), 18.0f * s, ImVec2(x + (width - extent.x) * 0.5f, top + (height - extent.y) * 0.5f), kColAccent, done);
			return false;
		}

		// Greyed rather than hidden, with the reason: a node that cannot be bought
		// yet is what makes a tree read as a tree.
		if (!node.buyable)
		{
			const std::string reason = sentence(node.blockedReason);
			const ImVec2      extent = textSize(body(), 15.0f * s, reason, width);
			text(dl, body(), 15.0f * s, ImVec2(x + (width - extent.x) * 0.5f, top - extent.y - 6.0f * s), kColTextFaint, reason, width);
		}

		return button(dl, "##buy", node.isUnlock ? "UNLOCK" : "UPGRADE", points(node.cost),
		              ImVec2(x, top), ImVec2(width, height), s, true, node.buyable);
	}
}

const SkillTreeView* SkillPanel::validateSelection()
{
	if (m_view.empty())
		return nullptr;

	// The tree can go away with the weapon, or with the "all trees" toggle.
	auto tree = std::find_if(m_view.begin(), m_view.end(),
		[this](const SkillTreeView& t) { return t.tree == m_activeTree; });
	if (tree == m_view.end())
		tree = m_view.begin();

	m_activeTree = tree->tree;

	const SkillNodeView* first = nullptr;
	for (auto& tier : tree->tiers)
		for (auto& node : tier.nodes)
		{
			if (node.id == m_selected)
				return &*tree;
			if (!first)
				first = &node;
		}

	m_selected = first ? first->id : std::string();
	return &*tree;
}

void SkillPanel::draw(const std::string& closeKey)
{
	if (!m_open)
		return;

	buildView(m_view, m_showEmptyTrees);

	const SkillTreeView* tree = validateSelection();

	// Bought after endPanel(), so the view on screen is never half old.
	std::string buyId;

	const Panel  panel = beginPanel("##skills", "SKILLS", closeKey);
	ImDrawList*  dl    = panel.dl;
	const float  s     = panel.s;

	// In 1080p pixels. The same split as the inventory's grid and detail pane.
	const float kListW  = 674.0f, kBodyH = 446.0f, kScrollW = 14.0f;
	const float kCardH  = 104.0f, kGap   = 10.0f;
	const float kTierH  = 28.0f,  kTierGap = 20.0f;
	const int   kColumns = 2;

	// Whose numbers the tree is showing.
	if (tree && !tree->representativeName.empty())
	{
		const float titleW = textSize(bold(), 34.0f * s, "SKILLS").x;
		text(dl, bold(), 18.0f * s, ImVec2(panel.left + titleW + 16.0f * s, panel.min.y + 32.0f * s), kColTextDim,
		     upper(tree->representativeName));
	}

	// --- Tabs --------------------------------------------------------------------
	{
		float x = panel.left;
		for (auto& t : m_view)
			if (tab(panel, x, upper(t.name), static_cast<size_t>((std::max)(t.spent, 0)), t.tree == m_activeTree))
				m_activeTree = t.tree; // from the next frame on

		const int         unspent = SkillSystem::Get()->unspentPoints();
		const std::string label   = (unspent > 0 ? points(unspent) : std::string("NO POINTS")) + " TO SPEND";
		const ImVec2      extent  = textSize(bold(), 18.0f * s, label);
		text(dl, bold(), 18.0f * s, ImVec2(panel.right - extent.x, panel.tabTop + (38.0f * s - extent.y) * 0.5f),
		     unspent > 0 ? kColAccent : kColTextFaint, label);
	}

	const ImVec2 detailMin(panel.left + (kListW + kScrollW + 18.0f) * s, panel.bodyTop);
	const ImVec2 detailMax(panel.right, panel.bodyTop + kBodyH * s);

	if (tree)
	{
		// --- Tree ----------------------------------------------------------------
		// The id carries the tree, so each keeps its own scroll position.
		ImGui::SetCursorScreenPos(ImVec2(panel.left, panel.bodyTop));
		ImGui::BeginChild(tree->name.c_str(), ImVec2((kListW + kScrollW) * s, kBodyH * s), 0, ImGuiWindowFlags_NoNav);
		{
			ImDrawList*  list   = ImGui::GetWindowDrawList();
			const ImVec2 origin = ImGui::GetCursorScreenPos(); // already scrolled
			const float  cardW  = (kListW - (kColumns - 1) * kGap) / kColumns * s;
			float        y      = origin.y;

			for (auto& tier : tree->tiers)
			{
				text(list, bold(), 16.0f * s, ImVec2(origin.x, y), tier.open ? kColText : kColTextFaint,
				     "TIER " + std::to_string(tier.tier));

				if (!tier.open)
				{
					// Spelled out rather than only greyed, so a locked tier says what
					// to do about it.
					const std::string need   = "Needs " + std::to_string(tier.pointsRequired) + " points spent here, "
					                         + std::to_string(tree->spent) + " so far";
					const ImVec2      extent = textSize(body(), 15.0f * s, need);
					text(list, body(), 15.0f * s, ImVec2(origin.x + kListW * s - extent.x, y + 1.0f * s), kColTextDim, need);
				}
				y += kTierH * s;

				for (size_t i = 0; i < tier.nodes.size(); ++i)
				{
					const SkillNodeView& node = tier.nodes[i];
					const ImVec2 from(std::floor(origin.x + (i % kColumns) * (cardW + kGap * s)),
					                  std::floor(y + (i / kColumns) * (kCardH + kGap) * s));
					const ImVec2 to(from.x + std::floor(cardW), from.y + std::floor(kCardH * s));

					ImGui::PushID(node.id.c_str());
					ImGui::SetCursorScreenPos(from);
					ImGui::InvisibleButton("##card", ImVec2(to.x - from.x, to.y - from.y));
					const bool hovered = ImGui::IsItemHovered();
					if (ImGui::IsItemActivated())
						m_selected = node.id;
					ImGui::PopID();

					if (hovered && node.buyable && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
						buyId = node.id;

					drawCard(list, node, tier.open, m_selected == node.id, hovered, from, to, s);
				}

				const size_t rows = (tier.nodes.size() + kColumns - 1) / kColumns;
				y += (rows * (kCardH + kGap) - kGap + kTierGap) * s;
			}

			// The cards are placed absolutely; this gives the child its height.
			ImGui::SetCursorScreenPos(ImVec2(origin.x, y - kTierGap * s - 1.0f));
			ImGui::Dummy(ImVec2(1.0f, 1.0f));
		}
		ImGui::EndChild();

		// --- Detail --------------------------------------------------------------
		dl->AddRectFilled(detailMin, detailMax, kColSlotEmpty, 4.0f * s);

		for (auto& tier : tree->tiers)
			for (auto& node : tier.nodes)
				if (node.id == m_selected && drawDetail(dl, *tree, tier, node, detailMin, detailMax, s))
					buyId = node.id;
	}
	else
	{
		const std::string title  = "No upgradeable weapon yet";
		const std::string hint   = "Only the Launcher and the Skull Staff have skills";
		const float       middle = (panel.left + panel.right) * 0.5f;
		const float       y      = panel.bodyTop + kBodyH * 0.5f * s;

		text(dl, body(), 20.0f * s, ImVec2(middle - textSize(body(), 20.0f * s, title).x * 0.5f, y - 24.0f * s), kColTextDim, title);
		text(dl, body(), 16.0f * s, ImVec2(middle - textSize(body(), 16.0f * s, hint).x * 0.5f, y + 4.0f * s), kColTextFaint, hint);
	}

	// --- Footer ----------------------------------------------------------------------
	text(dl, body(), 15.0f * s, ImVec2(panel.left, panel.max.y - 36.0f * s), kColTextFaint,
	     "Kills earn points     Double-click a skill to buy it");

	// Testing affordance, not shipping behaviour: a tree is meant to appear when
	// the run hands you a weapon in it.
	if (button(dl, "##alltrees", m_showEmptyTrees ? "OWNED TREES ONLY" : "SHOW ALL TREES", "",
	           ImVec2(panel.right - 150.0f * s, panel.max.y - 43.0f * s), ImVec2(150.0f * s, 28.0f * s), s * 0.8f, false))
		m_showEmptyTrees = !m_showEmptyTrees;

	endPanel();

	// buy() checks canBuy() itself, which is what makes a stale click harmless.
	if (!buyId.empty())
		SkillSystem::Get()->buy(buyId.c_str());
}
