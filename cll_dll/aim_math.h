// Pure math for the aim assist. No engine or game dependencies, so it can be
// checked in isolation. Coordinate system: Quake/GoldSrc. X forward, Y left,
// Z up, angles in degrees as [pitch, yaw, roll], positive pitch looks DOWN,
// positive yaw turns counter-clockwise seen from above.
#pragma once

#include <cmath>

namespace AimMath
{
constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kMaxPitch = 89.0f;

inline float Clamp( float v, float lo, float hi )
{
	return v < lo ? lo : ( v > hi ? hi : v );
}

inline bool IsFinite3( const float v[3] )
{
	return std::isfinite( v[0] ) && std::isfinite( v[1] ) && std::isfinite( v[2] );
}

// Wraps an angle into [-180, 180). Non-finite input becomes 0.
inline float NormalizeAngle( float a )
{
	if( !std::isfinite( a ) )
		return 0.0f;
	a = std::fmod( a, 360.0f );
	if( a >= 180.0f )
		a -= 360.0f;
	else if( a < -180.0f )
		a += 360.0f;
	return a;
}

inline void AngleToForward( const float angles[3], float out[3] )
{
	const float p = angles[0] * kDegToRad;
	const float y = angles[1] * kDegToRad;
	const float cp = std::cos( p ), sp = std::sin( p );
	const float cy = std::cos( y ), sy = std::sin( y );
	out[0] = cp * cy;
	out[1] = cp * sy;
	out[2] = -sp;
}

// Angles that look from "from" towards "to". Returns false if the points
// coincide. Roll is set to 0.
inline bool DirectionToAngles( const float from[3], const float to[3], float out[3] )
{
	const float dx = to[0] - from[0];
	const float dy = to[1] - from[1];
	const float dz = to[2] - from[2];
	const float horiz = std::sqrt( dx * dx + dy * dy );
	if( horiz * horiz + dz * dz < 1e-4f )
		return false;
	out[0] = -std::atan2( dz, horiz ) * kRadToDeg;
	out[1] = std::atan2( dy, dx ) * kRadToDeg;
	out[2] = 0.0f;
	return true;
}

// Angle in degrees between the directions of two angle triples.
inline float AngularDistance( const float a[3], const float b[3] )
{
	float fa[3], fb[3];
	AngleToForward( a, fa );
	AngleToForward( b, fb );
	const float dot = fa[0] * fb[0] + fa[1] * fb[1] + fa[2] * fb[2];
	return std::acos( Clamp( dot, -1.0f, 1.0f ) ) * kRadToDeg;
}

// Fraction of the remaining angle to cover this frame for an exponential
// approach with the given rate (1/seconds). Frame-rate independent.
// rate <= 0 or non-finite gives 0 (no movement).
inline float SmoothFactor( float rate, float frametime )
{
	if( !std::isfinite( rate ) || rate <= 0.0f || !std::isfinite( frametime ) )
		return 0.0f;
	const float dt = Clamp( frametime, 0.0f, 0.1f );
	return 1.0f - std::exp( -rate * dt );
}

// Moves cur towards want by "factor" of the shortest angular difference
// (factor 1 = arrive). If maxStepDeg > 0 the step vector length is capped.
// Pitch is kept within +-kMaxPitch, yaw is normalized, roll is copied.
inline void StepToward( const float cur[3], const float want[3], float factor, float maxStepDeg, float out[3] )
{
	factor = Clamp( std::isfinite( factor ) ? factor : 0.0f, 0.0f, 1.0f );
	float dp = NormalizeAngle( want[0] - cur[0] ) * factor;
	float dy = NormalizeAngle( want[1] - cur[1] ) * factor;
	if( maxStepDeg > 0.0f && std::isfinite( maxStepDeg ) )
	{
		const float mag = std::sqrt( dp * dp + dy * dy );
		if( mag > maxStepDeg )
		{
			const float k = maxStepDeg / mag;
			dp *= k;
			dy *= k;
		}
	}
	out[0] = Clamp( cur[0] + dp, -kMaxPitch, kMaxPitch );
	out[1] = NormalizeAngle( cur[1] + dy );
	out[2] = cur[2];
}

// Look-speed multiplier for touch friction. dist = angular distance of the
// target from the crosshair. 1 outside the radius, minScale at the centre,
// smooth in between. minScale is kept at >= 0.05 so the view never freezes.
inline float FrictionScale( float dist, float radius, float minScale )
{
	if( !std::isfinite( dist ) || !std::isfinite( radius ) || radius <= 0.0f || dist < 0.0f || dist >= radius )
		return 1.0f;
	minScale = Clamp( std::isfinite( minScale ) ? minScale : 1.0f, 0.05f, 1.0f );
	float t = dist / radius;
	t = t * t * ( 3.0f - 2.0f * t );
	return minScale + ( 1.0f - minScale ) * t;
}

// Silent aim changes the yaw in the usercmd but not the player's own view.
// This re-expresses a (forward, side) move made relative to yawFrom so that it
// produces the same world-space movement relative to yawTo.
inline void RotateMove( float fwd, float side, float yawFrom, float yawTo, float &outFwd, float &outSide )
{
	const float yf = yawFrom * kDegToRad, yt = yawTo * kDegToRad;
	const float fFx = std::cos( yf ), fFy = std::sin( yf );   // forward(yawFrom)
	const float fRx = std::sin( yf ), fRy = -std::cos( yf );  // right(yawFrom)
	const float tFx = std::cos( yt ), tFy = std::sin( yt );
	const float tRx = std::sin( yt ), tRy = -std::cos( yt );
	const float wx = fwd * fFx + side * fRx;
	const float wy = fwd * fFy + side * fRy;
	outFwd = wx * tFx + wy * tFy;
	outSide = wx * tRx + wy * tRy;
}
} // namespace AimMath
