#pragma once

#include <cmath>

// Minimal vector type for the cloth solver and its colliders: no Irrlicht, no
// PhysX, so both stay headless-testable (and portable to worker threads).
struct ClothVec3
{
	float x = 0.0f, y = 0.0f, z = 0.0f;

	ClothVec3() = default;
	ClothVec3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}

	ClothVec3 operator+(const ClothVec3& o) const { return ClothVec3(x + o.x, y + o.y, z + o.z); }
	ClothVec3 operator-(const ClothVec3& o) const { return ClothVec3(x - o.x, y - o.y, z - o.z); }
	ClothVec3 operator-()                   const { return ClothVec3(-x, -y, -z); }
	ClothVec3 operator*(float s)            const { return ClothVec3(x * s, y * s, z * s); }
	ClothVec3& operator+=(const ClothVec3& o) { x += o.x; y += o.y; z += o.z; return *this; }
	ClothVec3& operator-=(const ClothVec3& o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
	ClothVec3& operator*=(float s)            { x *= s;   y *= s;   z *= s;   return *this; }

	float dot(const ClothVec3& o) const { return x * o.x + y * o.y + z * o.z; }
	ClothVec3 cross(const ClothVec3& o) const
	{
		return ClothVec3(y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x);
	}
	float lengthSq() const { return x * x + y * y + z * z; }
	float length()   const { return std::sqrt(lengthSq()); }
	bool  finite()   const { return std::isfinite(x) && std::isfinite(y) && std::isfinite(z); }
};
