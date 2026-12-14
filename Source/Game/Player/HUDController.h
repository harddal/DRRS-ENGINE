#pragma once
#include <IGUIFont.h>

#include "anax/anax.hpp"

#include "Engine/Renderer/BitmapFont.h"

#include "PlayerData.h"

class HUDController
{
public:
    HUDController() = default;

    void init();
    void update(PlayerData &data, bool isInventoryDisplayed) const;
    void destroy();

	void hide(bool hide = true) { m_hide = hide; }
	bool isHidden() { return m_hide; }

private:
	bool m_hide = false;

    irr::video::ITexture
        *m_crosshair = nullptr, *m_crosshair_interact = nullptr, *m_ammobackground = nullptr;

	// Vital bars, from the Wenrexa UI kit in content/texture/ui/HUD. Health and
	// breath share the back plate and the segmented frame (the kit's V5 and V9
	// sets ship byte-identical copies); only the fill and the icon differ.
	irr::video::ITexture
		*m_bar_back = nullptr, *m_bar_border = nullptr,
		*m_health_fill = nullptr, *m_health_icon = nullptr,
		*m_breath_fill = nullptr, *m_breath_icon = nullptr,
		*m_dynamite_icon = nullptr;

	// Ammo readout digits. Sprite-sheet font baked by Tools/make_bitmap_font.py.
	BitmapFont m_ammoFont;

};
