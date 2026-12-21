#include "ConstraintRules.h"

#include <algorithm>

#undef min
#undef max

using namespace physx;

namespace
{
	PxVec3 toPx(const irr::core::vector3df& v) { return PxVec3(v.X, v.Y, v.Z); }
}

PxQuat constraintRotationFromX(PxVec3 axis)
{
	if (axis.magnitudeSquared() < 1e-12f)
		return PxQuat(PxIdentity);
	axis.normalize();

	const PxVec3 x(1.0f, 0.0f, 0.0f);
	const float  d = x.dot(axis);

	if (d > 0.99999f)
		return PxQuat(PxIdentity);
	if (d < -0.99999f)
		return PxQuat(PxPi, PxVec3(0.0f, 1.0f, 0.0f));

	const PxVec3 c = x.cross(axis);
	return PxQuat(c.x, c.y, c.z, 1.0f + d).getNormalized();
}

void resolveLengths(ConstraintDesc& desc, const ConstraintDesc& settings, float span)
{
	switch (desc.type)
	{
	case CT_ROPE:
	case CT_WINCH:
	case CT_DECOWIRE:
		// settings.length is the slack ADDED to the span. For a decorative wire
		// that is the only thing it means: nothing pulls on it, so the slack IS
		// the sag.
		desc.length = std::max(kConstraintMinLength, span + settings.length);
		break;

	case CT_ELASTIC:
		desc.length = std::max(kConstraintMinLength, span);
		break;

	case CT_HYDRAULIC:
	case CT_MUSCLE:
		// settings.length2 is how far it extends past the span (negative
		// contracts instead).
		desc.length  = std::max(kConstraintMinLength, span);
		desc.length2 = std::max(kConstraintMinLength, span + settings.length2);
		break;

	default:
		break;
	}
}

ConstraintFrames deriveFromClicks(const ConstraintDesc& settings, const ConstraintAttach& a,
                                  const ConstraintAttach& b, const PxVec3& bodyPosA)
{
	ConstraintFrames out;
	out.desc = settings;

	const int type = settings.type;

	const PxVec3 pa = toPx(a.point);
	const PxVec3 pb = toPx(b.point);
	PxVec3 na = toPx(a.normal);
	if (na.magnitudeSquared() < 1e-12f)
		na = PxVec3(0.0f, 1.0f, 0.0f);
	na.normalize();

	switch (type)
	{
	case CT_WELD:
		out.worldA = out.worldB = PxTransform((pa + pb) * 0.5f);
		break;

	case CT_AXIS:
	case CT_MOTOR:
		// GMod's axis: the first click's surface normal is the axle. Click a
		// wheel's face, then the body.
		out.worldA = out.worldB = PxTransform(pa, constraintRotationFromX(na));
		if (type == CT_MOTOR && settings.keyFwd < 0 && settings.keyBack < 0)
			out.drive = 1; // no keys: always running
		break;

	case CT_BALLSOCKET:
		// The pivot is the second click.
		out.worldA = out.worldB = PxTransform(pb);
		break;

	case CT_SLIDER:
	{
		PxVec3 dir = pb - pa;
		if (dir.magnitudeSquared() < 1e-6f)
			dir = na;
		const PxQuat q = constraintRotationFromX(dir);
		out.worldA = PxTransform(pa, q);
		out.worldB = PxTransform(pb, q);
		break;
	}

	case CT_NOCOLLIDE:
		out.worldA = out.worldB = PxTransform(pa);
		break;

	case CT_KEEPUPRIGHT:
		// Twist about world up stays free; the swing drive pulls the frame's X
		// (world up, at creation) back to vertical.
		out.worldA = out.worldB = PxTransform(bodyPosA, constraintRotationFromX(PxVec3(0.0f, 1.0f, 0.0f)));
		break;

	case CT_ROPE:
	case CT_WINCH:
	case CT_ELASTIC:
	case CT_HYDRAULIC:
	case CT_MUSCLE:
	case CT_DECOWIRE:
		out.worldA = PxTransform(pa);
		out.worldB = PxTransform(pb);
		resolveLengths(out.desc, settings, (pb - pa).magnitude());
		if (type == CT_MUSCLE && settings.keyFwd < 0)
			out.drive = 1; // no key: always flexing
		break;

	default:
		break;
	}

	return out;
}
