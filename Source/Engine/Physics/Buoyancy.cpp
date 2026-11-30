#include "Buoyancy.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#undef max
#undef min

using namespace physx;

namespace
{
	// A sample point in ACTOR space (not centre-of-mass space: shape local poses
	// are relative to the actor frame). halfCell is the half-size of the grid
	// cell the probe stands for, used to fade it in across the waterline rather
	// than switching it on when its centre crosses.
	struct Probe
	{
		PxVec3 local;
		PxVec3 halfCell;
		float  volume;
	};

	struct ProbeSet
	{
		std::vector<Probe> probes;
		float totalVolume = 0.0f;

		// Entry tracking for splashes: last step's wet fraction, and when this
		// body last splashed (wave clock), so a body wallowing at the surface
		// does not splash on every dip.
		float  lastWetFraction = 0.0f;
		double lastSplashTime  = -1.0e9;
	};

	// Grid cells along the shape's longest side; shorter sides get as many as
	// keep the cells roughly cubic, but never fewer than two -- a plank needs
	// probes on both sides of its long axis or it has nothing to right it.
	constexpr int kCellsAlongLongest = 4;
	constexpr int kMinCells          = 2;
	constexpr int kMaxCells          = 6;

	constexpr float kTwoPi               = 6.28318531f;
	constexpr float kSplashCooldown      = 0.4f;  // seconds
	constexpr float kFloatingWetFraction = 0.999f;

	// The swell: three waves at unrelated angles, lengths and phases so the
	// pattern never visibly repeats. Length and height scale off the main wave;
	// speed follows sqrt(length) as deep-water waves do.
	struct WaveTerm { float angle, lengthScale, heightScale, phase; };
	constexpr WaveTerm kWaves[] = {
		{  0.60f, 1.00f, 1.00f, 0.0f },
		{  1.82f, 0.61f, 0.50f, 2.1f },
		{ -0.10f, 0.37f, 0.30f, 4.3f },
	};
	constexpr int   kWaveCount      = sizeof(kWaves) / sizeof(kWaves[0]);
	constexpr float kWaveHeightSum  = 1.0f + 0.5f + 0.3f; // peak / waveHeight

	float s_waterDensity = 2.0f;
	float s_linearDrag   = 1.0f;
	float s_heaveDrag    = 8.0f;
	float s_angularDrag  = 2.0f;
	float s_waveHeight   = 0.0f;
	float s_waveLength   = 6.0f;
	float s_waveSpeed    = 1.8f;
	float s_driftSpeed   = 0.01f;
	float s_splashSpeed  = 2.0f;

	// Double: wave phase is omega * time, and a float clock loses the per-step
	// increment within an hour or two of play.
	double s_time = 0.0;

	std::unordered_map<const PxRigidActor*, ProbeSet> s_probeCache;

	bool waterMoves() { return s_waveHeight > 0.0f || s_driftSpeed > 0.0f; }

	float shapeVolume(const PxShape* shape)
	{
		// PhysX's mass at density 1 is the volume.
		const PxMassProperties props = PxRigidBodyExt::computeMassPropertiesFromShapes(&shape, 1);
		return props.mass > 0.0f && std::isfinite(props.mass) ? props.mass : 0.0f;
	}

	ProbeSet buildProbes(const PxRigidActor& actor)
	{
		ProbeSet set;

		const PxU32 shapeCount = actor.getNbShapes();
		std::vector<PxShape*> shapes(shapeCount);
		actor.getShapes(shapes.data(), shapeCount);

		for (PxShape* shape : shapes)
		{
			if (!(shape->getFlags() & PxShapeFlag::eSIMULATION_SHAPE))
				continue;

			const float volume = shapeVolume(shape);
			if (volume <= 0.0f)
				continue;

			const PxGeometryHolder geom  = shape->getGeometry();
			const PxTransform      local = shape->getLocalPose();
			const PxBounds3        bounds = PxGeometryQuery::getWorldBounds(geom.any(), local, 1.0f);
			const PxVec3           extent = bounds.getDimensions();

			const float longest = extent.maxElement();
			if (longest <= 0.0f)
				continue;

			const float cell = longest / kCellsAlongLongest;
			auto cellsFor = [cell](float side)
			{
				return std::min(kMaxCells, std::max(kMinCells, static_cast<int>(side / cell + 0.5f)));
			};
			const int nx = cellsFor(extent.x), ny = cellsFor(extent.y), nz = cellsFor(extent.z);
			const PxVec3 step(extent.x / nx, extent.y / ny, extent.z / nz);
			const PxVec3 halfCell = step * 0.5f;

			std::vector<PxVec3> inside;
			for (int i = 0; i < nx; ++i)
				for (int j = 0; j < ny; ++j)
					for (int k = 0; k < nz; ++k)
					{
						const PxVec3 p = bounds.minimum + PxVec3(
							(i + 0.5f) * step.x, (j + 0.5f) * step.y, (k + 0.5f) * step.z);

						// 0 = inside; drops the grid corners outside a sphere or
						// capsule. Box/sphere/capsule/convex are all supported.
						if (PxGeometryQuery::pointDistance(p, geom.any(), local) == 0.0f)
							inside.push_back(p);
					}

			// Too thin for any cell centre to land inside: one probe at the
			// shape's centre still floats it, just without righting torque.
			if (inside.empty())
			{
				set.probes.push_back({ local.p, extent * 0.5f, volume });
			}
			else
			{
				// Equal shares of the SHAPE's true volume, not of the kept cells'
				// volume -- the kept cells of a sphere overshoot it.
				const float share = volume / static_cast<float>(inside.size());
				for (const PxVec3& p : inside)
					set.probes.push_back({ p, halfCell, share });
			}

			set.totalVolume += volume;
		}

		return set;
	}

	// The still surface above the point: the highest zone top whose footprint
	// holds it, or false if it is in no zone. Only the XZ footprint and the floor
	// are tested, so a probe above the surface still gets an answer and can fade
	// in as it approaches.
	bool stillSurfaceAt(const std::vector<Buoyancy::WaterZone>& zones, const PxVec3& p, float& baseY)
	{
		bool found = false;
		for (const auto& zone : zones)
		{
			if (p.x < zone.first.X || p.x > zone.second.X ||
				p.z < zone.first.Z || p.z > zone.second.Z ||
				p.y < zone.first.Y)
				continue;

			if (!found || zone.second.Y > baseY)
				baseY = zone.second.Y;
			found = true;
		}
		return found;
	}

	// Surface height and water velocity at a point. Waves are linear (Airy):
	// the surface is sum(A cos(theta)), and water under it moves in orbits with
	// horizontal speed A*w*cos(theta) along the wave and vertical A*w*sin(theta),
	// both fading as exp(-k * depth).
	struct WaterState
	{
		float  surfaceY;
		PxVec3 velocity;
	};

	WaterState sampleWater(const PxVec3& p, float baseY)
	{
		WaterState state{ baseY, PxVec3(0.0f) };

		float cosTheta[kWaveCount], sinTheta[kWaveCount], k[kWaveCount], amplitudeW[kWaveCount];
		PxVec3 dir[kWaveCount];

		if (s_waveHeight > 0.0f && s_waveLength > 0.0f)
		{
			for (int i = 0; i < kWaveCount; ++i)
			{
				const WaveTerm& wave = kWaves[i];
				const float length = s_waveLength * wave.lengthScale;
				k[i] = kTwoPi / length;
				const float omega = k[i] * s_waveSpeed * std::sqrt(wave.lengthScale);
				const float amplitude = s_waveHeight * wave.heightScale;
				dir[i] = PxVec3(std::cos(wave.angle), 0.0f, std::sin(wave.angle));

				const float theta = static_cast<float>(std::fmod(
					k[i] * (dir[i].x * p.x + dir[i].z * p.z) - omega * s_time + wave.phase, 6.283185307179586));
				cosTheta[i]   = std::cos(theta);
				sinTheta[i]   = std::sin(theta);
				amplitudeW[i] = amplitude * omega;

				state.surfaceY += amplitude * cosTheta[i];
			}

			const float depth = std::max(0.0f, state.surfaceY - p.y);
			for (int i = 0; i < kWaveCount; ++i)
			{
				const float fade = std::exp(-k[i] * depth);
				state.velocity += dir[i] * (amplitudeW[i] * cosTheta[i] * fade);
				state.velocity.y += amplitudeW[i] * sinTheta[i] * fade;
			}
		}

		// Drift: direction wanders smoothly across space (tens of units) and
		// time (~90 s), so a pool's floaters travel together for a while, then
		// turn -- a fixed current would just pile everything on one wall.
		if (s_driftSpeed > 0.0f)
		{
			const float angle = 3.14159265f * static_cast<float>(
				std::sin(0.13 * p.x + 0.070 * s_time) + std::sin(0.11 * p.z - 0.053 * s_time + 1.7));
			state.velocity.x += std::cos(angle) * s_driftSpeed;
			state.velocity.z += std::sin(angle) * s_driftSpeed;
		}

		return state;
	}

	struct PendingForce { PxVec3 force, point; };
}

namespace Buoyancy
{
	void advance(float dtSeconds)
	{
		s_time += dtSeconds;
	}

	float surfaceHeight(float x, float z, float baseY)
	{
		return sampleWater(PxVec3(x, baseY, z), baseY).surfaceY;
	}

	Result apply(PxRigidDynamic& actor, const std::vector<WaterZone>& zones)
	{
		return applyBody(actor, actor.isSleeping(), zones, -1.0f);
	}

	Result applyBody(PxRigidBody& actor, bool sleeping, const std::vector<WaterZone>& zones,
	                 float densityOverride)
	{
		Result result;

		if (zones.empty())
			return result;

		PxScene* scene = actor.getScene();
		if (!scene)
			return result;

		// Buoyancy opposes gravity; gravity is along -Y in this project.
		const float g = -scene->getGravity().y;
		if (g <= 0.0f)
			return result;

		// Cheap reject before touching probes: does the body's box reach any
		// water at all? A sleeping body additionally has to straddle a surface
		// with the water moving -- anything else asleep stays asleep, because
		// any non-zero force wakes a PhysX body whatever 'autowake' says.
		const PxBounds3 bounds   = actor.getWorldBounds();
		const float     swell    = s_waveHeight * kWaveHeightSum;
		bool reachesWater = false;
		for (const auto& zone : zones)
		{
			if (bounds.maximum.x < zone.first.X || bounds.minimum.x > zone.second.X ||
				bounds.maximum.z < zone.first.Z || bounds.minimum.z > zone.second.Z ||
				bounds.maximum.y < zone.first.Y || bounds.minimum.y > zone.second.Y + swell)
				continue;

			if (sleeping && (!waterMoves() || bounds.maximum.y < zone.second.Y - swell))
				continue;

			reachesWater = true;
			break;
		}

		auto it = s_probeCache.find(&actor);
		if (!reachesWater)
		{
			if (it != s_probeCache.end())
				it->second.lastWetFraction = 0.0f;
			return result;
		}

		if (it == s_probeCache.end())
			it = s_probeCache.emplace(&actor, buildProbes(actor)).first;

		ProbeSet& set = it->second;
		if (set.probes.empty() || set.totalVolume <= 0.0f)
			return result;

		const PxTransform pose = actor.getGlobalPose();
		const PxMat33     rot(pose.q);
		const float       mass = actor.getMass();

		// Vertical reach of a rotated cell: the world-Y extent of an oriented
		// box with the cell's half-sizes.
		const PxVec3 absUp(std::fabs(rot.column0.y), std::fabs(rot.column1.y), std::fabs(rot.column2.y));

		// Collected first, applied after: whether to wake the body depends on
		// the wet fraction, which is only known once every probe is summed.
		static std::vector<PendingForce> pending;
		pending.clear();

		float wetVolume = 0.0f;

		for (const Probe& probe : set.probes)
		{
			const PxVec3 wp = pose.transform(probe.local);

			float baseY;
			if (!stillSurfaceAt(zones, wp, baseY))
				continue;

			const WaterState water = sampleWater(wp, baseY);

			const float halfHeight = std::max(1e-4f, absUp.dot(probe.halfCell));
			const float wet = std::min(1.0f, std::max(0.0f,
				(water.surfaceY - (wp.y - halfHeight)) / (2.0f * halfHeight)));
			if (wet <= 0.0f)
				continue;

			wetVolume += probe.volume * wet;

			const float density = (densityOverride > 0.0f) ? densityOverride : s_waterDensity;
			PxVec3 force(0.0f, density * g * probe.volume * wet, 0.0f);

			// Drag against the WATER, not the world, so waves and drift carry the
			// body instead of being damped away. In proportion to this probe's
			// share of the mass, so big and small bodies settle at the same rate.
			const PxVec3 relative  = PxRigidBodyExt::getVelocityAtPos(actor, wp) - water.velocity;
			const float  massShare = mass * (probe.volume / set.totalVolume) * wet;
			force -= relative * (s_linearDrag * massShare);
			force.y -= relative.y * (s_heaveDrag * massShare);

			pending.push_back({ force, wp });
		}

		const float wetFraction = wetVolume / set.totalVolume;

		if (wetVolume > 0.0f)
		{
			// Only a body AT the surface is kept awake by moving water; one that
			// has settled on the bottom may sleep. Otherwise wakeup=false so a
			// body on calm water sleeps once it stops.
			const bool floating = wetFraction < kFloatingWetFraction;
			const bool wake     = floating && waterMoves();

			for (const PendingForce& f : pending)
				PxRigidBodyExt::addForceAtPos(actor, f.force, f.point, PxForceMode::eFORCE, wake);

			actor.addTorque(-actor.getAngularVelocity() * (s_angularDrag * wetFraction),
			                PxForceMode::eACCELERATION, wake);

			result.wet = true;
		}

		// Splash on the step the body goes from dry to wet coming down fast.
		const PxVec3 comVelocity = actor.getLinearVelocity();
		if (set.lastWetFraction <= 0.0f && wetFraction > 0.0f &&
			-comVelocity.y >= s_splashSpeed &&
			s_time - set.lastSplashTime >= kSplashCooldown)
		{
			const PxVec3 com = pose.transform(actor.getCMassLocalPose().p);
			float baseY = 0.0f;
			if (!stillSurfaceAt(zones, com, baseY))
				baseY = bounds.minimum.y; // centre overhangs the pool edge
			const float surfaceY = sampleWater(com, baseY).surfaceY;

			result.entered     = true;
			result.splashPoint = irr::core::vector3df(com.x, surfaceY, com.z);
			result.impactSpeed = -comVelocity.y;
			result.volume      = set.totalVolume;
			set.lastSplashTime = s_time;
		}

		set.lastWetFraction = wetFraction;
		return result;
	}

	void forget(const PxRigidActor* actor) { s_probeCache.erase(actor); }
	void forgetAll()                       { s_probeCache.clear(); }

	float colliderVolume(const PxRigidActor& actor)
	{
		const PxU32 shapeCount = actor.getNbShapes();
		std::vector<PxShape*> shapes(shapeCount);
		actor.getShapes(shapes.data(), shapeCount);

		float volume = 0.0f;
		for (const PxShape* shape : shapes)
			if (shape->getFlags() & PxShapeFlag::eSIMULATION_SHAPE)
				volume += shapeVolume(shape);
		return volume;
	}

	float waterDensity()                 { return s_waterDensity; }
	void  setWaterDensity(float density) { s_waterDensity = std::max(0.0f, density); }

	float linearDrag()                   { return s_linearDrag; }
	void  setLinearDrag(float perSecond) { s_linearDrag = std::max(0.0f, perSecond); }

	float heaveDrag()                    { return s_heaveDrag; }
	void  setHeaveDrag(float perSecond)  { s_heaveDrag = std::max(0.0f, perSecond); }

	float angularDrag()                  { return s_angularDrag; }
	void  setAngularDrag(float perSecond){ s_angularDrag = std::max(0.0f, perSecond); }

	float waveHeight()                   { return s_waveHeight; }
	void  setWaveHeight(float units)     { s_waveHeight = std::max(0.0f, units); }

	float waveLength()                   { return s_waveLength; }
	void  setWaveLength(float units)     { s_waveLength = std::max(0.1f, units); }

	float waveSpeed()                    { return s_waveSpeed; }
	void  setWaveSpeed(float unitsPerSecond) { s_waveSpeed = std::max(0.0f, unitsPerSecond); }

	float driftSpeed()                   { return s_driftSpeed; }
	void  setDriftSpeed(float unitsPerSecond) { s_driftSpeed = std::max(0.0f, unitsPerSecond); }

	float splashSpeed()                  { return s_splashSpeed; }
	void  setSplashSpeed(float unitsPerSecond) { s_splashSpeed = std::max(0.0f, unitsPerSecond); }
}
