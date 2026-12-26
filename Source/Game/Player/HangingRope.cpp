#include "HangingRope.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "Engine/Physics/Constraints/RopeVisual.h"
#include "Engine/Physics/PhysicsManager.h"

using irr::core::vector3df;

float HangingRopes::g_length = 12.0f;
float HangingRopes::g_width  = 0.045f;

float RopeClimber::g_climbSpeed = 2.6f;
float RopeClimber::g_lowerSpeed = 3.6f;
float RopeClimber::g_swayAccel  = 3.5f;
float RopeClimber::g_swaySpeed  = 1.6f;
float RopeClimber::g_swayDrag   = 1.1f;

namespace
{
	const float kUnrollSpeed = 9.0f;   // units/sec, about how fast the drawn end falls
	const float kMinLength   = 1.5f;   // less than this is not worth climbing
	const float kFloorGap    = 0.1f;   // the end hangs just clear of the floor

	const float kTouchRadius = 0.6f;
	const float kAimRadius   = 0.22f;
	const float kBoltRadius  = 0.35f;

	const float kTopAlong = 0.5f;      // hands stop this far below the bolt

	// The fastest the hands are drawn onto the rope, on top of undoing the
	// frame's own movement. Keeps a grab from the edge of reach from snapping.
	const float kMaxPull = 6.0f;       // units/sec

	struct Rope
	{
		unsigned  id = 0;
		vector3df anchor;
		int       ammoType = 0;
		float     fullLength = 0.0f;
		float     unrolled   = 0.0f;
		bool      held = false;
		vector3df heldPoint;
		std::unique_ptr<RopeVisual> visual;
	};

	std::vector<std::unique_ptr<Rope>> s_ropes;
	unsigned    s_nextId = 1;
	const char* s_prompt = nullptr;

	Rope* find(unsigned id)
	{
		if (id != 0)
			for (auto& rope : s_ropes)
				if (rope->id == id)
					return rope.get();
		return nullptr;
	}

	// Distance between a vertical rope and a line segment, by sampling. The
	// segments here are arm's length, so a few centimetres of error is nothing.
	float distanceToRope(const Rope& rope, const vector3df& from, const vector3df& to)
	{
		const int kSteps = 24;
		float best = 1e9f;
		for (int i = 0; i <= kSteps; ++i)
		{
			const vector3df p = from + (to - from) * (static_cast<float>(i) / kSteps);
			const float y = irr::core::clamp(p.Y, rope.anchor.Y - rope.unrolled, rope.anchor.Y);
			best = std::min(best, p.getDistanceFrom(vector3df(rope.anchor.X, y, rope.anchor.Z)));
		}
		return best;
	}
}

// ---------------------------------------------------------------------------
// Ropes
// ---------------------------------------------------------------------------

unsigned HangingRopes::hang(const vector3df& anchor, int ammoType)
{
	float length = g_length;

	// Characters excluded: whoever is standing underneath must not shorten it.
	const auto below = PhysicsManager::Get()->raycast(anchor, vector3df(0.0f, -1.0f, 0.0f),
		length + kFloorGap, RHG_ANY_HIT, RHG_CHARACTER);
	if (below.hit && below.data.hasBlock)
		length = std::min(length, anchor.Y - below.data.block.position.y - kFloorGap);

	if (length < kMinLength)
		return 0;

	std::unique_ptr<Rope> rope(new Rope());
	rope->id         = s_nextId++;
	rope->anchor     = anchor;
	rope->ammoType   = ammoType;
	rope->fullLength = length;
	rope->visual.reset(new RopeVisual(g_width, RS_ROPE));

	s_ropes.push_back(std::move(rope));
	return s_ropes.back()->id;
}

void HangingRopes::takeDown(unsigned id)
{
	s_ropes.erase(std::remove_if(s_ropes.begin(), s_ropes.end(),
		[id](const std::unique_ptr<Rope>& r) { return r->id == id; }), s_ropes.end());
}

bool HangingRopes::exists(unsigned id) { return find(id) != nullptr; }
int  HangingRopes::count()             { return static_cast<int>(s_ropes.size()); }

int HangingRopes::ammoTypeOf(unsigned id)
{
	const Rope* rope = find(id);
	return rope ? rope->ammoType : 0;
}

vector3df HangingRopes::anchorOf(unsigned id)
{
	const Rope* rope = find(id);
	return rope ? rope->anchor : vector3df();
}

float HangingRopes::lengthOf(unsigned id)
{
	const Rope* rope = find(id);
	return rope ? rope->unrolled : 0.0f;
}

unsigned HangingRopes::touching(const vector3df& grip)
{
	// From the waist to an arm above the head, so a jump at a rope that ends
	// overhead catches it.
	const vector3df low  = grip + vector3df(0.0f, -0.4f, 0.0f);
	const vector3df high = grip + vector3df(0.0f,  0.9f, 0.0f);

	unsigned best = 0;
	float    bestDistance = kTouchRadius;
	for (auto& rope : s_ropes)
	{
		const float d = distanceToRope(*rope, low, high);
		if (d < bestDistance)
		{
			bestDistance = d;
			best = rope->id;
		}
	}
	return best;
}

unsigned HangingRopes::aimedAt(const vector3df& eye, const vector3df& dir, float reach, bool& atBolt)
{
	atBolt = false;
	const vector3df end = eye + dir * reach;

	unsigned best = 0;
	float    bestDistance = kAimRadius;
	for (auto& rope : s_ropes)
	{
		// The bolt first: up close it and the top of its rope are the same aim.
		const float along = irr::core::clamp((rope->anchor - eye).dotProduct(dir), 0.0f, reach);
		if ((eye + dir * along).getDistanceFrom(rope->anchor) < kBoltRadius)
		{
			atBolt = true;
			return rope->id;
		}

		const float d = distanceToRope(*rope, eye, end);
		if (d < bestDistance)
		{
			bestDistance = d;
			best = rope->id;
		}
	}
	return best;
}

void HangingRopes::setHeld(unsigned id, const vector3df& point)
{
	if (Rope* rope = find(id))
	{
		rope->held      = true;
		rope->heldPoint = point;
	}
}

void        HangingRopes::setPrompt(const char* text) { s_prompt = text; }
const char* HangingRopes::prompt()                    { return s_prompt; }

void HangingRopes::update(float dt)
{
	for (auto& rope : s_ropes)
	{
		rope->unrolled = std::min(rope->unrolled + kUnrollSpeed * dt, rope->fullLength);
		rope->visual->updateLoose(rope->anchor, rope->unrolled, rope->held ? &rope->heldPoint : nullptr, dt);
		rope->held = false;
	}
}

void HangingRopes::clearAll()
{
	s_ropes.clear();
	s_prompt = nullptr;
}

// ---------------------------------------------------------------------------
// Climbing
// ---------------------------------------------------------------------------

void RopeClimber::grab(unsigned rope, const vector3df& grip)
{
	m_rope  = rope;
	m_along = irr::core::clamp(grip.getDistanceFrom(HangingRopes::anchorOf(rope)),
		kTopAlong, std::max(HangingRopes::lengthOf(rope), kTopAlong));
	m_alongBefore = m_along;
}

void RopeClimber::sway(vector3df& velocity, const vector3df& push, float dt)
{
	const float already = velocity.dotProduct(push);
	if (push.getLengthSQ() > 0.0001f && already < g_swaySpeed)
		velocity += push * std::min(g_swayAccel * dt, g_swaySpeed - already);

	velocity *= std::exp(-g_swayDrag * dt);
}

void RopeClimber::move(const vector3df& grip, vector3df& step, vector3df& velocity, float climb, float dt)
{
	m_alongBefore = m_along;

	if (climb > 0.0f)
		m_along = std::max(m_along - g_climbSpeed * dt, std::min(m_along, kTopAlong));
	else if (climb < 0.0f)
		m_along = std::min(m_along + g_lowerSpeed * dt, std::max(m_along, HangingRopes::lengthOf(m_rope)));

	const vector3df reach    = grip + step - HangingRopes::anchorOf(m_rope);
	const float     distance = reach.getLength();
	const vector3df outward  = distance > 0.01f ? reach / distance : vector3df(0.0f, -1.0f, 0.0f);

	const float limit = step.getLength() + kMaxPull * dt;
	step     += outward * irr::core::clamp(m_along - distance, -limit, limit);
	velocity -= outward * velocity.dotProduct(outward);
}

void RopeClimber::settle(const vector3df& grip)
{
	if (m_along == m_alongBefore)
		return;

	m_along = irr::core::clamp(grip.getDistanceFrom(HangingRopes::anchorOf(m_rope)),
		std::min(m_along, m_alongBefore), std::max(m_along, m_alongBefore));
}
