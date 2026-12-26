#include "HUDController.h"
#include "HangingRope.h"

#include <cmath>
#include <string>

#include "Engine/Engine.h"
#include "Game/Item/ItemDatabase.h"

#include "Game/Components.h"

#include "PlayerController.h"


void HUDController::init()
{
	// The HUD draws sprite sub-rects in pixels (renderImage2DRegion), so these
	// must not be downscaled by the texture quality cap.
	RenderManager::ScopedUncappedTextures uncapped;

	m_crosshair = RenderManager::Get()->driver()->getTexture("content/texture/ui/crosshair/crosshair001.png");
	if (!m_crosshair) {
		spdlog::error("Failed to load texture asset: m_crosshair");
	}

	m_crosshair_interact = RenderManager::Get()->driver()->getTexture("content/texture/ui/crosshair/crosshair087.png");
	if (!m_crosshair_interact) {
		spdlog::error("Failed to load texture asset: m_crosshair_interact");
	}

	auto loadHud = [](const char* path) -> irr::video::ITexture* {
		irr::video::ITexture* tex = RenderManager::Get()->driver()->getTexture(path);
		if (!tex) {
			spdlog::error("Failed to load HUD texture: {}", path);
		}
		return tex;
	};

	m_bar_back    = loadHud("content/texture/ui/HUD/ProgressBar_05/BarV5_Bar.png");
	m_bar_border  = loadHud("content/texture/ui/HUD/ProgressBar_05/BarV5_ProgressBarBorder.png");
	m_health_fill = loadHud("content/texture/ui/HUD/ProgressBar_05/BarV5_ProgressBar.png");
	m_health_icon = loadHud("content/texture/ui/HUD/Icons/Icon28.png");
	m_breath_fill = loadHud("content/texture/ui/HUD/ProgressBar_09/BarV9_ProgressBar.png");
	m_breath_icon = loadHud("content/texture/ui/HUD/Icons/Icon11.png");
	m_dynamite_icon = loadHud("content/texture/ui/HUD/Icons/Icon34.png");   // the fused bomb

	m_ammobackground = loadHud("content/texture/ui/HUD/Icons/Arrows03.png");
	m_ammoFont.load("content/texture/font/hud_condensed_bold.json");

}

void HUDController::update(PlayerData &data, bool isInventoryDisplayed) const
{
	auto &player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	const float uiScale = static_cast<float>(RenderManager::Get()->getConfiguration().height) / 1080.0f;
	auto S = [uiScale](int px) -> int { return static_cast<int>(px * uiScale); };
	const int screenW = RenderManager::Get()->getConfiguration().width;
	const int screenH = RenderManager::Get()->getConfiguration().height;
	const irr::core::vector2di crosshairCenter(
		screenW / 2 - S(m_crosshair->getSize().Width) / 2,
		screenH / 2 - S(m_crosshair->getSize().Height) / 2);

	if (!m_hide)
	{

		if (player.isValid()) {

			// Underwater is a renderer post-process pass now ("underwater",
			// RenderManager::updateUnderwaterPass) -- not a HUD overlay.

			// --- DEATH SCREEN EFFECT ---
			if (data.currentHealth <= 0)
			{
				RenderManager::Get()->renderRectangle2D(
					irr::core::rect<irr::s32>(0, 0, RenderManager::Get()->getConfiguration().width, RenderManager::Get()->getConfiguration().height),
					irr::video::SColor(120, 255, 0, 0)
				);
			}

			// --- CROSSHAIR ---
			// Not while seated on a mounted gun: the view runs straight through
			// it, so "Interact" would sit under the crosshair the whole time.
			if (!isInventoryDisplayed && !(g_PlayerController && g_PlayerController->isMounted())) {
				/*RenderManager::Get()->renderImage2D(
					m_crosshair,
					_crosshair_center_position);*/

				auto hit = RenderManager::Get()->raycastWorldPosition(
					player.getComponent<CameraComponent>().camera->getAbsolutePosition(),
					player.getComponent<CameraComponent>().targetNode->getAbsolutePosition(),
					true);

				// A rope in reach takes USE ahead of whatever is behind it.
				if (const char* ropePrompt = HangingRopes::prompt()) {
					auto value = irr::core::stringw(ropePrompt);

					RenderManager::Get()->renderText2D(
						value,
						TEXT_DEFAULT_FONT::SMALL,
						irr::core::rect<irr::s32>(
							crosshairCenter.X - (int)(value.size() * 4 / 2),
							crosshairCenter.Y + S(48), 0, 0));
				}
				else if (hit.node) {
					// A static prop with an onInteraction script gets the same
					// prompt. Checked first: prop nodes carry no entity id, so the
					// lookup below would resolve one to whatever owns id 0.
					if (PropManager::Get() && PropManager::Get()->isInteractableNode(hit.node) &&
						Math::Stable_3D_Distance(player.getComponent<CameraComponent>().camera->getAbsolutePosition(), hit.point) < _player_interact_distance) {
						auto value = irr::core::stringw(L"Interact");

						RenderManager::Get()->renderText2D(
							value,
							TEXT_DEFAULT_FONT::SMALL,
							irr::core::rect<irr::s32>(
								crosshairCenter.X - (int)(value.size() * 4 / 2),
								crosshairCenter.Y + S(48), 0, 0));
					}

					auto target = WorldManager::Get()->managerSystem()->getEntityByID(hit.node->getID());
					if (target.isValid()) {
						// The same reach the use key gives it; see PlayerData.h.
						const float reach = target.hasComponent<ItemComponent>()
							? _player_item_interact_distance : _player_interact_distance;

						if ((target.hasComponent<InteractionComponent>() || target.hasComponent<ItemComponent>()) &&
							Math::Stable_3D_Distance(player.getComponent<CameraComponent>().camera->getAbsolutePosition(), hit.point) < reach) {
							/*RenderManager::Get()->renderImage2D(
								m_crosshair_interact,
								_crosshair_center_position,
								irr::video::SColor(255, 51, 51, 255));*/

							if (target.hasComponent<ItemComponent>()) {
								const ItemDef& item = ItemDatabase::Get(target.getComponent<ItemComponent>().item);
								auto value = irr::core::stringw(L"Pickup ");
								value += irr::core::stringw(item.name.c_str());

								RenderManager::Get()->renderText2D(
									value,
									TEXT_DEFAULT_FONT::SMALL,
									irr::core::rect<irr::s32>((crosshairCenter.X - (int)(value.size() * 4 / 2)) - 8,
										crosshairCenter.Y + S(48), 0, 0));
							}
							else {
								// The entity's own wording when it set one
								// (interaction::prompt): "Open", "Close",
								// "Locked". A locked door has nothing else to
								// say it with, and "Interact" on one invites a
								// press that does nothing.
								const std::string custom =
									target.hasComponent<InteractionComponent>()
										? target.getComponent<InteractionComponent>().prompt
										: std::string();

								auto value = custom.empty()
									? irr::core::stringw(L"Interact")
									: irr::core::stringw(custom.c_str());

								RenderManager::Get()->renderText2D(
									value,
									TEXT_DEFAULT_FONT::SMALL,
									irr::core::rect<irr::s32>(
										crosshairCenter.X - (int)(value.size() * 4 / 2),
										crosshairCenter.Y + S(48), 0, 0));
							}
						}
						else if (target.hasComponent<NPCComponent>()) {
							// Ported from the old three-value disposition to FACTION.
							// Still commented out along with the rest of the crosshair
							// art in this function - un-commenting this block alone
							// would draw a reticle nothing else here draws.
							//
							// Note this asks the question the RIGHT way round: hostility
							// is a relation, so it is isHostile(target -> player), not a
							// property read off the target on its own.
							/*if (isHostile(target, player))
							{
								RenderManager::Get()->renderImage2D(
									m_crosshair_interact,
									_crosshair_center_position,
									irr::video::SColor(255, 255, 51, 51));
							}
							else if (factionOf(target) == FACTION::PLAYER)
							{
								RenderManager::Get()->renderImage2D(
									m_crosshair_interact,
									_crosshair_center_position,
									irr::video::SColor(255, 51, 255, 51));
							}
							else
							{
								RenderManager::Get()->renderImage2D(
									m_crosshair_interact,
									_crosshair_center_position,
									irr::video::SColor(255, 175, 175, 175));
							}*/
						}
						else if ((target.hasComponent<DamageReceiverComponent>()))
						{
							/*RenderManager::Get()->renderImage2D(
								m_crosshair_interact,
								_crosshair_center_position,
								irr::video::SColor(255, 175, 175, 175));*/
						}
					}
				}
			}

			// --- VITALS (health + breath) ---
			// Two bars stacked bottom-left, Wenrexa UI kit art: a dark back plate,
			// the coloured fill on top of it, then the segmented frame over both
			// (its four cells read as quarters). Layout is in 1080p pixels and goes
			// through S(); the bars draw at kBar x the kit's native size.
			//
			// The fills are flat colour, so a partial bar is the whole fill texture
			// squeezed into a narrower rect -- identical to cropping it, and it
			// needs no source-rect support in RenderManager::Image2D.
			const double now   = Engine::Get()->getCurrentTime();   // ms
			const float  pulse = 0.5f + 0.5f * sinf(static_cast<float>(now) * 0.012f);   // ~2 Hz

			constexpr float kBar      = 1.25f;
			constexpr int   kMargin   = 28;    // from the left and bottom edges
			constexpr int   kIconCol  = 64;    // icon column width; bars start after it
			constexpr int   kIconGap  = 12;
			constexpr int   kRowPitch = 62;    // health row centre -> breath row centre; clears the two icons

			const bool barsLoaded = m_bar_back && m_bar_border;

			const int barX  = S(kMargin + kIconCol + kIconGap);
			const int barW  = barsLoaded ? S(static_cast<int>(m_bar_back->getSize().Width  * kBar)) : 0;
			const int barH  = barsLoaded ? S(static_cast<int>(m_bar_back->getSize().Height * kBar)) : 0;
			// The frame is larger than the plate and centred on it.
			const int bdrW  = barsLoaded ? S(static_cast<int>(m_bar_border->getSize().Width  * kBar)) : 0;
			const int bdrH  = barsLoaded ? S(static_cast<int>(m_bar_border->getSize().Height * kBar)) : 0;

			auto withAlpha = [](irr::video::SColor c, float a) {
				c.setAlpha(static_cast<irr::u32>(irr::core::clamp(a, 0.0f, 1.0f) * c.getAlpha()));
				return c;
			};

			// One bar row centred on rowCY. trail >= fill draws a ghosted copy of
			// the fill out to trail (the chunk just lost); pass trail <= fill for none.
			auto drawVitalRow = [&](int rowCY, irr::video::ITexture* fillTex, float fill, float trail,
				float alpha, irr::video::ITexture* icon, int iconH1080, irr::video::SColor iconColor)
			{
				const irr::video::SColor white = withAlpha(irr::video::SColor(255, 255, 255, 255), alpha);

				if (barsLoaded)
				{
					const int y = rowCY - barH / 2;
					RenderManager::Get()->renderImage2DScaled(m_bar_back,
						irr::core::rect<irr::s32>(barX, y, barX + barW, y + barH), white);

					if (fillTex)
					{
						const int trailW = static_cast<int>(barW * irr::core::clamp(trail, 0.0f, 1.0f));
						const int fillW  = static_cast<int>(barW * irr::core::clamp(fill,  0.0f, 1.0f));
						if (trailW > fillW)
							RenderManager::Get()->renderImage2DScaled(fillTex,
								irr::core::rect<irr::s32>(barX, y, barX + trailW, y + barH),
								withAlpha(irr::video::SColor(255, 255, 255, 255), alpha * 0.35f));
						if (fillW > 0)
							RenderManager::Get()->renderImage2DScaled(fillTex,
								irr::core::rect<irr::s32>(barX, y, barX + fillW, y + barH), white);
					}

					const int bx = barX - (bdrW - barW) / 2;
					const int by = rowCY - bdrH / 2;
					RenderManager::Get()->renderImage2DScaled(m_bar_border,
						irr::core::rect<irr::s32>(bx, by, bx + bdrW, by + bdrH), white);
				}

				if (icon)
				{
					// Fit by height, keep the aspect, centre in the icon column.
					const int ih = S(iconH1080);
					const int iw = ih * static_cast<int>(icon->getSize().Width) / static_cast<int>(icon->getSize().Height);
					const int ix = S(kMargin) + (S(kIconCol) - iw) / 2;
					const int iy = rowCY - ih / 2;
					RenderManager::Get()->renderImage2DScaled(icon,
						irr::core::rect<irr::s32>(ix, iy, ix + iw, iy + ih), withAlpha(iconColor, alpha));
				}
			};

			const int healthCY = screenH - S(kMargin + kIconCol / 2);

			// --- HEALTH ---
			{
				int maxHealth = player.hasComponent<DamageReceiverComponent>()
					? player.getComponent<DamageReceiverComponent>().threshold : 100;
				if (maxHealth <= 0)
					maxHealth = 100;

				const float healthFrac = irr::core::clamp(
					static_cast<float>(data.currentHealth) / static_cast<float>(maxHealth), 0.0f, 1.0f);

				// Damage trail: after a hit the lost chunk lingers as a ghost of the
				// fill, holds briefly, then drains down to the new value. Healing
				// snaps it up. Statics, like the old low-health blink: update() is
				// const and there is only ever one local player HUD.
				static float  s_trail     = 1.0f;
				static float  s_prevFrac  = 1.0f;
				static double s_lastTime  = 0.0;
				static double s_holdUntil = 0.0;

				const float dt = irr::core::clamp(static_cast<float>((now - s_lastTime) / 1000.0), 0.0f, 0.1f);
				s_lastTime = now;

				if (healthFrac >= s_trail)
					s_trail = healthFrac;
				else if (healthFrac < s_prevFrac)
					s_holdUntil = now + 450.0;
				if (now > s_holdUntil)
					s_trail = irr::core::max_(healthFrac, s_trail - 0.8f * dt);
				s_prevFrac = healthFrac;

				// Below a quarter the icon throbs, as the old one blinked.
				const bool  low       = data.currentHealth > 0 && healthFrac < 0.25f;
				const float iconAlpha = low ? 0.35f + 0.65f * pulse : 1.0f;

				drawVitalRow(healthCY, m_health_fill, healthFrac, s_trail, 1.0f,
					m_health_icon, kIconCol, withAlpha(irr::video::SColor(255, 255, 255, 255), iconAlpha));
			}

			// --- BREATH ---
			// A second bar above health. Faded in while holding breath and while
			// refilling (breathHudAlpha), so it is invisible for anyone who never
			// goes under. Pulses when low; once the air is gone and damage is
			// being dealt the icon turns red and the view gets a red pulse.
			if (data.breathHudAlpha > 0.01f && data.currentHealth > 0)
			{
				float alpha = data.breathHudAlpha;
				if (data.breathFraction < 0.25f && !data.isDrowning)
					alpha *= 0.45f + 0.55f * pulse;

				const irr::video::SColor iconColor = data.isDrowning
					? irr::video::SColor(255, 255, 90, 80)
					: irr::video::SColor(255, 150, 235, 230);

				drawVitalRow(healthCY - S(kRowPitch), m_breath_fill, data.breathFraction, 0.0f, alpha,
					m_breath_icon, 40, iconColor);

				// Drowning: a faint red tint over the whole view, in time with the pulse,
				// on top of the hurt sound each damage tick already plays.
				if (data.isDrowning)
				{
					RenderManager::Get()->renderRectangle2D(
						irr::core::rect<irr::s32>(0, 0, screenW, screenH),
						irr::video::SColor(static_cast<irr::u32>(20.0f + 40.0f * pulse), 120, 0, 0));
				}
			}

			// --- AMMO ---
			// Asked of the weapon every frame rather than read from a cached
			// PlayerData field. The old ammoDisplayValue was the same stale-copy
			// pattern that already bites health — currentHealth is refreshed from
			// the component once a frame, and anything written to the copy is
			// overwritten before it is read. There is no reason to repeat that.
			if (auto* weapons = g_PlayerController ? g_PlayerController->weaponController() : nullptr)
			{
				const int magazine = weapons->currentDisplayAmmo();

				// -1 means this weapon has no ammunition readout at all — melee
				// and the pitchfork. Nothing is drawn rather than a zero.
				if (magazine >= 0)
				{
					const int reserve = weapons->currentReserveAmmo();

					// Arrows03 from the UI kit: two chevron brackets around the readout,
					// bottom-right, centred on the health row. The image is one piece with
					// the chevrons at its ends, so each is drawn on its own (as a region)
					// and placed against the text: the arrows scale independently of it.
					// The magazine is large, the reserve smaller and dimmer, baselines
					// aligned.
					constexpr float kArrowScale = 0.8f;
					constexpr int   kArrowSrcW  = 40;      // each chevron's columns in Arrows03 (0-39, 157-196)
					constexpr int   kAmmoMargin = 28;
					constexpr float kMagPx      = 46.0f;   // 1080p font sizes
					constexpr float kReservePx  = 24.0f;
					constexpr int   kTextPad    = 10;      // chevron to text

					const std::string magText = std::to_string(magazine);
					// The staff and the crossbow have no pool behind them, so the
					// separator is only drawn when there is a second number.
					const std::string resText = reserve >= 0 ? "/ " + std::to_string(reserve) : std::string();

					const float magPx = kMagPx * uiScale;
					const float resPx = kReservePx * uiScale;
					const float gap   = 6.0f * uiScale;

					auto groupWidth = [&](const std::string& mag, const std::string& res) {
						if (!m_ammoFont.isLoaded())
							return static_cast<float>((mag.size() + (res.empty() ? 0 : res.size() + 1)) * 8);
						return m_ammoFont.measure(mag, magPx)
							+ (res.empty() ? 0.0f : gap + m_ammoFont.measure(res, resPx));
					};

					// The space between the chevrons is sized for three-digit counts
					// rather than for the current text, so the brackets hold still as
					// the numbers tick down; it only widens for a longer count.
					const float textW  = groupWidth(magText, resText);
					const float innerW = irr::core::max_(textW, groupWidth("000", resText.empty() ? std::string() : "/ 000"));

					const int arrowW = S(static_cast<int>(kArrowSrcW * kArrowScale));
					const int arrowH = m_ammobackground
						? S(static_cast<int>(m_ammobackground->getSize().Height * kArrowScale)) : S(60);
					const int rightX = screenW - S(kAmmoMargin);                      // right chevron's outer edge
					const int innerR = rightX - arrowW - S(kTextPad);
					const int innerL = innerR - static_cast<int>(innerW + 0.5f);
					const int leftX  = innerL - S(kTextPad) - arrowW;
					const int arrowY = healthCY - arrowH / 2;

					if (m_ammobackground)
					{
						const int texW = static_cast<int>(m_ammobackground->getOriginalSize().Width);
						const int texH = static_cast<int>(m_ammobackground->getOriginalSize().Height);
						const irr::video::SColor arrowColor(230, 255, 255, 255);
						RenderManager::Get()->renderImage2DRegion(m_ammobackground,
							irr::core::rect<irr::s32>(leftX, arrowY, leftX + arrowW, arrowY + arrowH),
							irr::core::rect<irr::s32>(0, 0, kArrowSrcW, texH), arrowColor);
						RenderManager::Get()->renderImage2DRegion(m_ammobackground,
							irr::core::rect<irr::s32>(rightX - arrowW, arrowY, rightX, arrowY + arrowH),
							irr::core::rect<irr::s32>(texW - kArrowSrcW, 0, texW, texH), arrowColor);
					}

					const float startX = (innerL + innerR) * 0.5f - textW * 0.5f;

					if (m_ammoFont.isLoaded())
					{
						const float baseline = healthCY + m_ammoFont.digitHeight(magPx) * 0.5f;
						const float shadow   = irr::core::max_(1.0f, 2.0f * uiScale);

						const irr::video::SColor shadowColor(150, 0, 0, 0);
						const irr::video::SColor magColor = magazine == 0
							? irr::video::SColor(255, 255, 90, 80)
							: irr::video::SColor(255, 245, 245, 245);
						const irr::video::SColor resColor = reserve == 0
							? irr::video::SColor(255, 220, 110, 100)
							: irr::video::SColor(255, 175, 190, 195);

						m_ammoFont.draw(magText, startX + shadow, baseline + shadow, magPx, shadowColor);
						m_ammoFont.draw(magText, startX,          baseline,          magPx, magColor);

						if (!resText.empty())
						{
							const float resX = startX + m_ammoFont.measure(magText, magPx) + gap;
							m_ammoFont.draw(resText, resX + shadow, baseline + shadow, resPx, shadowColor);
							m_ammoFont.draw(resText, resX,          baseline,          resPx, resColor);
						}
					}
					else
					{
						// Sheet failed to load (already logged): the stock font, so
						// the count is never simply missing.
						const irr::core::stringw value((magText + (resText.empty() ? "" : " " + resText)).c_str());
						RenderManager::Get()->renderText2D(
							value,
							TEXT_DEFAULT_FONT::SMALL,
							irr::core::rect<irr::s32>(static_cast<int>(startX), healthCY - 5, 0, 0),
							irr::video::SColor(255, 255, 255, 255));
					}
				}
			}

			// --- DYNAMITE ---
			// Sticks carried for the grenade key: the fused-bomb icon and a count,
			// one row above the ammo readout, right-aligned to the same margin.
			// Drawn only while there are any -- an "x0" beside every weapon would
			// be noise for a player who has never picked one up. Independent of
			// the weapon in hand, so it shows with fists or the pitchfork too.
			if (auto* weapons = g_PlayerController ? g_PlayerController->weaponController() : nullptr)
			{
				const int sticks = static_cast<int>(weapons->reserveAmmo(AMMO_DYNAMITE));
				if (sticks > 0)
				{
					constexpr int   kRightMargin = 28;
					constexpr int   kIconH       = 46;
					constexpr int   kIconGapPx   = 8;
					constexpr float kCountPx     = 30.0f;

					const float countPx = kCountPx * uiScale;
					const std::string text = "x" + std::to_string(sticks);
					const int rowCY = healthCY - S(kRowPitch);

					const float textW = m_ammoFont.isLoaded()
						? m_ammoFont.measure(text, countPx)
						: static_cast<float>(text.size() * 8);
					const int textX = screenW - S(kRightMargin) - static_cast<int>(textW + 0.5f);

					if (m_dynamite_icon)
					{
						const int ih = S(kIconH);
						const int iw = ih * static_cast<int>(m_dynamite_icon->getSize().Width)
						                  / static_cast<int>(m_dynamite_icon->getSize().Height);
						const int ix = textX - S(kIconGapPx) - iw;
						RenderManager::Get()->renderImage2DScaled(m_dynamite_icon,
							irr::core::rect<irr::s32>(ix, rowCY - ih / 2, ix + iw, rowCY + ih - ih / 2),
							irr::video::SColor(255, 255, 255, 255));
					}

					if (m_ammoFont.isLoaded())
					{
						const float baseline = rowCY + m_ammoFont.digitHeight(countPx) * 0.5f;
						const float shadow   = irr::core::max_(1.0f, 2.0f * uiScale);
						m_ammoFont.draw(text, textX + shadow, baseline + shadow, countPx, irr::video::SColor(150, 0, 0, 0));
						m_ammoFont.draw(text, static_cast<float>(textX), baseline, countPx, irr::video::SColor(255, 245, 245, 245));
					}
					else
					{
						RenderManager::Get()->renderText2D(
							irr::core::stringw(text.c_str()),
							TEXT_DEFAULT_FONT::SMALL,
							irr::core::rect<irr::s32>(textX, rowCY - 5, 0, 0),
							irr::video::SColor(255, 255, 255, 255));
					}
				}
			}
		}
	}
}

void HUDController::destroy()
{

}
