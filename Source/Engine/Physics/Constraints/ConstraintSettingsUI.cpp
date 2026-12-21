#include "ConstraintSettingsUI.h"

#include <IMGUI/imgui.h>

#include "Engine/Input/InputMap.h"

const int kConstraintMenuOrder[CT_COUNT] = {
	CT_WELD, CT_NOCOLLIDE, CT_AXIS, CT_BALLSOCKET, CT_SLIDER, CT_MOTOR,
	CT_ROPE, CT_ELASTIC, CT_WINCH, CT_HYDRAULIC, CT_MUSCLE, CT_KEEPUPRIGHT,
	CT_DECOWIRE
};

namespace
{
	// Numpad only: the rest of the keyboard already drives the player.
	const int   kKeyValues[] = { -1, KEYBOARD_KEY::KEY_NUMPAD0, KEYBOARD_KEY::KEY_NUMPAD1, KEYBOARD_KEY::KEY_NUMPAD2, KEYBOARD_KEY::KEY_NUMPAD3, KEYBOARD_KEY::KEY_NUMPAD4,
	                             KEYBOARD_KEY::KEY_NUMPAD5, KEYBOARD_KEY::KEY_NUMPAD6, KEYBOARD_KEY::KEY_NUMPAD7, KEYBOARD_KEY::KEY_NUMPAD8, KEYBOARD_KEY::KEY_NUMPAD9 };
	const char* kKeyNames[]  = { "None", "Numpad 0", "Numpad 1", "Numpad 2", "Numpad 3", "Numpad 4",
	                             "Numpad 5", "Numpad 6", "Numpad 7", "Numpad 8", "Numpad 9" };
	const int   kKeyCount    = static_cast<int>(sizeof(kKeyValues) / sizeof(kKeyValues[0]));

	bool keyCombo(const char* label, int& key)
	{
		int index = 0;
		for (int i = 0; i < kKeyCount; ++i)
			if (kKeyValues[i] == key)
				index = i;

		if (ImGui::Combo(label, &index, kKeyNames, kKeyCount))
		{
			key = kKeyValues[index];
			return true;
		}
		return false;
	}

	// The look of a drawn rope or wire. Shared by every type that draws one.
	bool styleCombo(ConstraintDesc& s)
	{
		bool changed = false;

		if (ImGui::BeginCombo("Look", ropeStyleName(s.style)))
		{
			for (int r = 0; r < RS_COUNT; ++r)
				if (ImGui::Selectable(ropeStyleName(r), r == s.style) && r != s.style)
				{
					s.style = r;
					changed = true;
				}
			ImGui::EndCombo();
		}

		return changed;
	}

	void hint(const char* text)
	{
		ImGui::SameLine();
		ImGui::TextDisabled("(?)");
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", text);
	}

	// The key rows for a type, or nothing for a type without keys.
	bool drawKeys(ConstraintDesc& s)
	{
		bool changed = false;

		switch (s.type)
		{
		case CT_MOTOR:
			changed |= keyCombo("Forward key", s.keyFwd);
			changed |= keyCombo("Reverse key", s.keyBack);
			changed |= ImGui::Checkbox("Toggle (press to start / stop)", &s.toggle);
			hint("Off: runs while the key is held. With no keys at all, it runs all the time (tool gun) "
			     "or as its start state says (authored).");
			break;

		case CT_WINCH:
			changed |= keyCombo("Reel in key", s.keyFwd);
			changed |= keyCombo("Pay out key", s.keyBack);
			break;

		case CT_HYDRAULIC:
			changed |= keyCombo("Toggle key", s.keyFwd);
			break;

		case CT_MUSCLE:
			changed |= keyCombo("On / off key", s.keyFwd);
			hint("With no key it runs all the time (tool gun) or as its start state says (authored).");
			break;

		default:
			break;
		}

		return changed;
	}

	bool hasKeys(int type)
	{
		return type == CT_MOTOR || type == CT_WINCH || type == CT_HYDRAULIC || type == CT_MUSCLE;
	}
}

const char* constraintHelp(int type)
{
	switch (type)
	{
	case CT_WELD:        return "Click two things to fix them together.";
	case CT_NOCOLLIDE:   return "Click two things: they stop colliding with each other and nothing else changes.";
	case CT_AXIS:        return "Click the wheel's face first (its surface normal is the axle), then what it turns on.";
	case CT_BALLSOCKET:  return "Click the moving part first, then the pivot point. It swings freely about the pivot.";
	case CT_SLIDER:      return "Click two points: the parts slide along the line between them.";
	case CT_MOTOR:       return "Like Axis, but driven. Click the wheel's face, then the body. Hold the keys to drive it.";
	case CT_ROPE:        return "Click two points. The rope pulls, never pushes, unless Rigid is ticked.";
	case CT_ELASTIC:     return "Click two points: a spring at its current length.";
	case CT_WINCH:       return "A rope whose length you change with the keys.";
	case CT_HYDRAULIC:   return "A rod that extends and retracts each time its key is pressed.";
	case CT_MUSCLE:      return "A rod that keeps extending and retracting while switched on.";
	case CT_KEEPUPRIGHT: return "Click one prop: it holds the tilt it has now (stand it straight first with the gravity gun). It still turns freely about vertical.";
	case CT_DECOWIRE:    return "Scenery only: a wire or rope that hangs between two points and holds nothing up. Both ends may be plain world geometry, so no physics prop is needed.";
	default:             return "";
	}
}

bool drawConstraintTypeCombo(const char* label, int& type)
{
	bool changed = false;

	if (ImGui::BeginCombo(label, constraintTypeName(type)))
	{
		for (int t : kConstraintMenuOrder)
		{
			if (ImGui::Selectable(constraintTypeName(t), t == type) && t != type)
			{
				type    = t;
				changed = true;
			}
		}
		ImGui::EndCombo();
	}

	return changed;
}

bool drawConstraintSettings(ConstraintDesc& s, int flags)
{
	bool changed = false;
	const int t = s.type;

	ImGui::PushID("constraint_settings");

	// --- Type-specific
	switch (t)
	{
	case CT_AXIS:
		changed |= ImGui::SliderFloat("Friction", &s.friction, 0.0f, 500.0f, "%.0f");
		hint("Braking torque per rad/s of spin. 0 spins freely.");
		break;

	case CT_MOTOR:
		changed |= ImGui::SliderFloat("Speed (deg/s)", &s.speed, 0.0f, 1440.0f, "%.0f");
		changed |= ImGui::SliderFloat("Torque", &s.torque, 0.0f, 50000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
		hint("The most twist the motor can apply. Too little and it stalls under load.");
		changed |= ImGui::SliderFloat("Friction", &s.friction, 0.0f, 2000.0f, "%.0f");
		hint("Braking torque while it is not driven. 0 lets it coast.");
		break;

	case CT_ROPE:
		changed |= ImGui::SliderFloat("Extra length", &s.length, -2.0f, 20.0f, "%.2f");
		hint("Added to the distance between the two ends. 0 = taut.");
		changed |= ImGui::Checkbox("Rigid", &s.rigid);
		hint("Pushes as well as pulls: a rod instead of a rope.");
		changed |= ImGui::SliderFloat("Width", &s.width, 0.0f, 0.2f, "%.3f");
		changed |= styleCombo(s);
		break;

	case CT_DECOWIRE:
		changed |= ImGui::SliderFloat("Sag", &s.length, 0.0f, 20.0f, "%.2f");
		hint("Slack added to the distance between the two ends - nothing pulls on a decorative "
		     "wire, so this is exactly how much it droops. 0 = dead straight.");
		changed |= ImGui::SliderFloat("Width", &s.width, 0.0f, 0.2f, "%.3f");
		changed |= styleCombo(s);
		break;

	case CT_ELASTIC:
		changed |= ImGui::SliderFloat("Stiffness", &s.stiffness, 10.0f, 20000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
		changed |= ImGui::SliderFloat("Damping", &s.damping, 0.0f, 1000.0f, "%.0f");
		changed |= ImGui::SliderFloat("Width", &s.width, 0.0f, 0.2f, "%.3f");
		changed |= styleCombo(s);
		break;

	case CT_WINCH:
		changed |= ImGui::SliderFloat("Speed (units/s)", &s.speed, 0.1f, 30.0f, "%.1f");
		changed |= ImGui::SliderFloat("Extra length", &s.length, -2.0f, 20.0f, "%.2f");
		changed |= ImGui::SliderFloat("Width", &s.width, 0.0f, 0.2f, "%.3f");
		changed |= styleCombo(s);
		break;

	case CT_HYDRAULIC:
		changed |= ImGui::SliderFloat("Extends by", &s.length2, -10.0f, 10.0f, "%.2f");
		hint("Negative contracts instead.");
		changed |= ImGui::SliderFloat("Speed (units/s)", &s.speed, 0.1f, 30.0f, "%.1f");
		changed |= ImGui::SliderFloat("Springiness", &s.stiffness, 0.0f, 20000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
		hint("0 = a rigid rod. Anything else is a spring of that stiffness.");
		if (s.stiffness > 0.0f)
			changed |= ImGui::SliderFloat("Damping", &s.damping, 0.0f, 1000.0f, "%.0f");
		changed |= ImGui::SliderFloat("Width", &s.width, 0.0f, 0.2f, "%.3f");
		changed |= styleCombo(s);
		break;

	case CT_MUSCLE:
		changed |= ImGui::SliderFloat("Extends by", &s.length2, -10.0f, 10.0f, "%.2f");
		changed |= ImGui::SliderFloat("Seconds per cycle", &s.speed, 0.1f, 10.0f, "%.2f");
		changed |= ImGui::SliderFloat("Width", &s.width, 0.0f, 0.2f, "%.3f");
		changed |= styleCombo(s);
		break;

	case CT_SLIDER:
		changed |= ImGui::SliderFloat("Rail width", &s.width, 0.0f, 0.2f, "%.3f");
		break;

	case CT_KEEPUPRIGHT:
		changed |= ImGui::SliderFloat("Strength", &s.stiffness, 10.0f, 50000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
		changed |= ImGui::SliderFloat("Damping", &s.damping, 0.0f, 5000.0f, "%.0f");
		changed |= ImGui::SliderFloat("Max torque", &s.torque, 0.0f, 50000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
		hint("0 = unlimited.");
		break;

	default:
		break;
	}

	// --- Limits
	if (t == CT_AXIS || t == CT_MOTOR)
	{
		changed |= ImGui::Checkbox("Limited", &s.limited);
		hint("Stops the turn between two angles about the axle, in degrees from where it was made.");
		if (s.limited)
		{
			changed |= ImGui::DragFloatRange2("Range (deg)", &s.limitLo, &s.limitHi, 1.0f, -359.9f, 359.9f, "lo %.0f", "hi %.0f");
		}
	}
	else if (t == CT_SLIDER)
	{
		changed |= ImGui::Checkbox("Limited", &s.limited);
		hint("Stops the slide between two distances along the rail, in units from where it was made.");
		if (s.limited)
		{
			changed |= ImGui::DragFloatRange2("Range (units)", &s.limitLo, &s.limitHi, 0.05f, -1000.0f, 1000.0f, "lo %.2f", "hi %.2f");
		}
	}
	else if (t == CT_BALLSOCKET)
	{
		changed |= ImGui::Checkbox("Limited", &s.limited);
		hint("Stops the swing inside a cone around the frame's X axis.");
		if (s.limited)
		{
			changed |= ImGui::SliderFloat("Cone Y (deg)", &s.coneY, 0.1f, 179.9f, "%.0f");
			changed |= ImGui::SliderFloat("Cone Z (deg)", &s.coneZ, 0.1f, 179.9f, "%.0f");
		}
	}

	// --- Servo
	if (t == CT_MOTOR)
	{
		changed |= ImGui::Checkbox("Servo", &s.servo);
		hint("Hold an angle instead of spinning: a drawbridge, a valve wheel. Torque caps how hard it pushes.");
		if (s.servo)
		{
			changed |= ImGui::SliderFloat("Target (deg)", &s.servoTarget, -359.9f, 359.9f, "%.0f");
			changed |= ImGui::SliderFloat("Stiffness", &s.servoStiffness, 10.0f, 200000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
		}
	}

	// --- Keys
	if (!(flags & CSF_NO_KEYS) && hasKeys(t))
	{
		if (flags & CSF_KEYS_FOLD)
		{
			if (ImGui::TreeNode("Player keys (advanced)"))
			{
				changed |= drawKeys(s);
				ImGui::TreePop();
			}
		}
		else
		{
			changed |= drawKeys(s);
		}
	}

	// --- Common. A decorative wire has no joint, so break strength and collision
	// have nothing to act on.
	if (t != CT_NOCOLLIDE && t != CT_KEEPUPRIGHT && !constraintIsDecorative(t))
	{
		ImGui::Spacing();
		ImGui::Separator();

		changed |= ImGui::SliderFloat("Break strength", &s.breakMult, 0.0f, 100.0f, "%.1f x weight");
		hint("Snaps under a load this many times the heavier prop's weight. 0 = never breaks.");

		changed |= ImGui::Checkbox("Collide with each other", &s.collide);
		hint("Off is steadier for parts that touch.");
	}

	ImGui::PopID();
	return changed;
}
