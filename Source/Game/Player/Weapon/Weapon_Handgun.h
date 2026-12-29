#pragma once

#include "../WeaponData.h"
#include "WeaponEffects.h"

// ---------------------------------------------------------------------------
// Weapon_Handgun — semi-automatic, magazine-fed pistol (berghmann_animated.glb:
// the Berghmann HC refit onto pistol_animated.glb's arms and clips).
//
// NOT Weapon_Pistol: that name belongs to the legacy sci-fi blaster, which is
// kept untouched. The display name is still "Pistol".
//
// Three things set this .glb apart from the rest of the glTF pack, and each one
// changes how the code below is written:
//
//  * The gun is SKINNED. Slide, magazine and top round are bones in one skinned
//    buffer, not rigid parts with geometry of their own, so the MeshPart helpers
//    (resolveMeshPart / setMeshPartVisible) have nothing to address. The magazine
//    cannot be hidden while away — the clips keep a single magazine on screen
//    throughout anyway — and ammunition is credited on the FRAME it seats rather
//    than off measured displacement. Brass is spawned from an offset on the
//    'weapon' joint instead of handed off from an animated round.
//
//  * It is in METRES, not centimetres: the Sketchfab root's 0.01 and the
//    Armature's 100 cancel. The viewmodel scale is therefore 1.0, not the pack's
//    0.01, and every joint-space offset below is in metres.
//
//  * It ships separately named clips rather than one take. GltfImport lays
//    them end to end in file order; the frame table in init() is that layout,
//    each range inset by a frame where two clips share a boundary key. The
//    slide-lock behaviour (locked back when empty, never racked on a draw or a
//    tactical reload) is authored into it by Tools/author_pistol_clips.py.
// ---------------------------------------------------------------------------
class Weapon_Handgun : public PlayerWeapon
{
public:
	void precache();
	void init();
	void update();
	void persist();
	void destroy();
	void equip();
	void unequip();
	void startUnequip() override;
	bool isUnequipping() const override { return m_state == State::Unequipping; }
	void idle();
	void move();
	void fire();
	void reload();

	int displayAmmo() const override { return m_rounds; }
	void saveMagState(WeaponMagState& out) const override
	{
		out.slots[0] = m_rounds;
		out.slots[1] = m_chamberEmpty ? 1 : 0;
	}
	void loadMagState(const WeaponMagState& in) override
	{
		if (in.slots[0] >= 0)
			m_rounds = (in.slots[0] < m_magSize ? in.slots[0] : m_magSize);
		if (in.slots[1] >= 0)
			m_chamberEmpty = (in.slots[1] != 0);
	}

	WeaponEffects* debugEffects() override { return &m_effects; }

private:
	enum class State
	{
		Idle,
		Equipping,
		Unequipping,
		Firing,    // "fire" -> Idle
		Reloading, // "reload" / "reload_empty" -> Idle
	};

	State m_state = State::Idle;

	// --- Trigger -------------------------------------------------------------
	// Semi-automatic: one round per PRESS. The interval only stops a fast
	// clicker from outrunning the slide; the edge is what limits the cadence.
	bool  m_triggerHeld  = false;
	float m_lastFireTime = 0.0f;
	static constexpr float m_fireInterval = 75.0f; // ms

	// The authored fire clip is 0.42 s, which would cap a fast clicker well
	// below what a pistol does. At 1.7x the slide cycles in ~0.25 s.
	static constexpr float m_fireSpeed = 1.7f;

	int m_damage = 10;

	// --- Spread --------------------------------------------------------------
	// Accurate when deliberate, loose when spammed: each shot adds bloom that
	// bleeds off quickly once the trigger is left alone.
	float m_bloom = 0.0f;
	static constexpr float m_spreadMin    = 0.003f;
	static constexpr float m_spreadMax    = 0.045f;
	static constexpr float m_bloomPerShot = 0.009f;
	static constexpr float m_bloomDecay   = 0.05f; // per second

	// --- Magazine ------------------------------------------------------------
	static const int m_magSize = 12;
	int m_rounds = m_magSize;

	// Set when the last round goes. The slide is then locked back: every clip
	// switches to its "*_empty" twin, and the reload is the one that finishes by
	// dropping the slide.
	bool m_chamberEmpty = false;

	// --- Clip speeds ---------------------------------------------------------
	static constexpr float m_reloadSpeed     = 1.15f; // 1.13 s authored -> 0.99 s
	static constexpr float m_emptySpeed      = 1.15f; // 1.62 s authored -> 1.41 s

	// --- Frames (engine timeline, see init()) --------------------------------
	static const int m_ejectFrame          = 51;  // slide fully back in "fire"
	static const int m_ejectFrameLast      = 187; // ... and in "fire_last"
	static const int m_magOutFrameEmpty    = 7;
	static const int m_magInFrameEmpty     = 21;  // seated: ammunition credited here
	static const int m_slideFrameEmpty     = 41;  // slide dropped after the swap
	static const int m_magOutFrame         = 117;
	static const int m_magInFrame          = 131;

	// --- Audio leads ---------------------------------------------------------
	// Seconds from the start of each .wav to its transient, converted to frames
	// at the current clip speed by soundLeadFrames(). Measured off this gun's own
	// recordings (see the path table in the .cpp); re-measure if one is re-recorded.
	static constexpr float m_removeMagLeadSec = 0.153f; // magazine leaving the well
	static constexpr float m_insertMagLeadSec = 0.110f;
	// The take is a full rack: pulled back at 0.03 s, slammed home at 0.30 s. The
	// lead is the SLAM's, so the pull falls on the hand taking hold of the slide.
	static constexpr float m_slideLeadSec     = 0.298f;

	bool m_magOutPlayed  = false;
	bool m_magInPlayed   = false;
	bool m_slidePlayed   = false;
	bool m_ammoCredited  = false;
	bool m_ejectPending  = false;
	int  m_ejectAtFrame  = m_ejectFrame;

	WeaponEffects m_effects;

	irr::video::ITexture* m_crosshair = nullptr;

	void enterState(State next);
	void playEmptyVariant(const char* clip, const char* emptyClip);
	void creditMagazine();
	void playDryFire();
	void ejectSpentCase();
	void updateReloadEvents(float frame, int magOut, int magIn, int slideFrame);
};
