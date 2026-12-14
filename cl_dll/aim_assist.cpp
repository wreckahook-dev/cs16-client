// Aim assist for cs16-client. Players only. Runs on any server, any mode.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "hud.h"
#include "cl_util.h"
#include "const.h"
#include "cl_entity.h"
#include "entity_state.h"
#include "pmtrace.h"
#include "pm_defs.h"
#include "event_api.h"
#include "net_api.h"
#include "usercmd.h"
#include "triangleapi.h"
#include "studio.h"

#include "aim_math.h"
#include "aim_assist.h"

bool CL_IsDead(); // health.cpp

namespace
{
// Standard GoldSrc hulls, used when the entity state carries none. Not measured.
const float kStandHalf = 36.0f, kDuckHalf = 18.0f;
// Approximate head radius in units, sizes the free zone. Not measured.
const float kHeadRadius = 5.0f;

const int kMaxPoints = 32;
const int kMaxScanEntities = 1024;
const float kStandMinZ = -kStandHalf, kStandMaxZ = kStandHalf;
const float kDuckMinZ = -kDuckHalf, kDuckMaxZ = kDuckHalf;

// Standard HITGROUP_* numbers (dlls/monsters.h).
const int kUnsetId = -1;
const int kHitGroupHead = 1;
const int kHitGroupChest = 2;
const int kHitGroupStomach = 3;

// Weapon classnames the weapon filter treats as "not a gun". Source: the weapon table of
// ReGameDLL_CS (weapon_knife, weapon_c4, weapon_hegrenade, weapon_smokegrenade).
// weapon_flashbang follows the same naming but was not in the part of that table I could
// read. Not yet checked against your client: set aim_debug 1 and switch weapons to see
// the names your HUD reports.
const char *const kNonGunNames[] = { "weapon_knife", "weapon_c4", "weapon_hegrenade", "weapon_smokegrenade", "weapon_flashbang" };
const int kNonGunCount = (int)( sizeof( kNonGunNames ) / sizeof( kNonGunNames[0] ) );

// UNVERIFIED: the usual CS 1.6 pistol classnames. Not read from your tree. Pistols are
// tapped by the triggerbot; a weapon not in this list is held down instead.
const char *const kPistolNames[] = { "weapon_p228", "weapon_glock18", "weapon_usp", "weapon_elite", "weapon_fiveseven", "weapon_deagle" };
const int kPistolCount = (int)( sizeof( kPistolNames ) / sizeof( kPistolNames[0] ) );

// UNVERIFIED: the usual CS 1.6 sniper classnames (scout, AWP, SG550, G3SG1). Not read from
// your tree; aim_debug 1 prints the names your HUD reports.
const char *const kSniperNames[] = { "weapon_scout", "weapon_awp", "weapon_sg550", "weapon_g3sg1" };
const int kSniperCount = (int)( sizeof( kSniperNames ) / sizeof( kSniperNames[0] ) );

const float kHitboxMaxAge = 0.15f;  // seconds; older bone data is ignored
const float kTriggerReach = 8192.0f;
const int kMaxHitboxes = 128;

// All defaults are UNCALIBRATED; tune them on the device.
cvar_t *c_mode;        // 0 off, 1 on
cvar_t *c_fov;         // aim cone, degrees, at medium range
cvar_t *c_range;       // max distance in units, 0 = unlimited
cvar_t *c_time;        // smoothing time, seconds (lower = faster)
cvar_t *c_maxspeed;    // turn speed cap, degrees per second
cvar_t *c_height;      // head point: 0 = feet, 1 = top of hull
cvar_t *c_chest;       // chest point, same scale
cvar_t *c_zone;        // free zone size in head radii, 0 = pull to the centre
cvar_t *c_rcs;         // recoil compensation, 0..1
cvar_t *c_userspeed;   // swipe speed (deg/s) that fully releases the assist
cvar_t *c_near;        // chest blend starts at this distance, units
cvar_t *c_far;         // chest blend is complete at this distance, units
cvar_t *c_pre;         // 1 = slow pre-aim while not shooting
cvar_t *c_pre_range;   // pre-aim only for bots closer than this, units
cvar_t *c_pre_fov;     // pre-aim cone, degrees
cvar_t *c_pre_time;    // pre-aim smoothing time, seconds
cvar_t *c_pre_speed;   // pre-aim speed cap, degrees per second
cvar_t *c_pre_zone;    // pre-aim free zone, head radii
cvar_t *c_teamcheck;
cvar_t *c_visible;
cvar_t *c_friction;
cvar_t *c_friction_min;
cvar_t *c_usebones;    // 1 = aim at the real head and chest hitboxes
cvar_t *c_multipoint;  // 1 = if the head is hidden, try other visible parts
cvar_t *c_weaponfilter;
cvar_t *c_sniper;      // 1 = full assist with sniper rifles without holding attack
cvar_t *c_lock;
cvar_t *c_lock_margin;
cvar_t *c_triggerbot;
cvar_t *c_esp, *c_esp_name, *c_esp_dist, *c_esp_team, *c_esp_range;
cvar_t *c_debug;

// Triggerbot pistol tap: flips every command while the shot is on an enemy.
int g_triggerPhase = 0;
// Held weapon classname as reported by the HUD. Empty = never supplied.
char g_weaponName[48] = "";

struct HitboxSnapshot
{
	float time;
	bool valid[3];
	float pos[3][3];
};
HitboxSnapshot g_hitboxes[MAX_PLAYERS + 1];
bool g_everCaptured = false;
bool g_warnedHitgroup = false;

void WarnOnce( bool &flag, const char *msg )
{
	if( flag )
		return;
	flag = true;
	gEngfuncs.pfnConsolePrint( msg );
}

struct State
{
	float punch[3];        // latest from the refdef
	float applied[2];      // recoil offset currently subtracted from the view
	bool  rcsLatched;      // keep compensating until this spray has settled
	float velocity[2];     // spring state, deg/s
	float lastOut[2];      // view angles left by the previous frame
	bool  haveLast;
	float release;         // 0..1, how much the player has taken over
	int   target;          // entity index of the current target, 0 = none
	float lookScale;
	bool  wasPreAim;
	bool  triggerOn;       // the triggerbot fired on the previous command
};
State s = { {0,0,0}, {0,0}, false, {0,0}, {0,0}, false, 0.0f, 0, 1.0f, false, false };

float Cv( const cvar_t *c, float fallback )
{
	return ( c && std::isfinite( c->value ) ) ? c->value : fallback;
}

// Traces against other players need the same setup the game's own bullet code uses
// (EV_HLDM_FireBullets in ev_hldm.cpp): predict the players, push the movement state and
// make every player except ourselves solid. Without it a trace can pass straight through a
// player, so line of sight and the triggerbot misjudge. Create one object per scan.
class PlayerTraceScope
{
public:
	explicit PlayerTraceScope( const cl_entity_t *me )
	{
		gEngfuncs.pEventAPI->EV_SetUpPlayerPrediction( false, true );
		gEngfuncs.pEventAPI->EV_PushPMStates();
		gEngfuncs.pEventAPI->EV_SetSolidPlayers( me ? me->index - 1 : -1 );
	}
	~PlayerTraceScope()
	{
		gEngfuncs.pEventAPI->EV_PopPMStates();
	}
	PlayerTraceScope( const PlayerTraceScope & ) = delete;
	PlayerTraceScope &operator=( const PlayerTraceScope & ) = delete;
};

// True when the server told us which team we are on. With no team info (free for all, or the
// team message not received) the team check cannot tell anyone apart, so everyone counts as
// an enemy instead of nobody being targetable.
bool MyTeamKnown( const cl_entity_t *me )
{
	const int t = g_PlayerExtraInfo[me->index].teamnumber;
	return t == TEAM_TERRORIST || t == TEAM_CT;
}

bool NameInList( const char *name, const char *const *list, int count )
{
	for( int i = 0; i < count; i++ )
	{
		if( std::strcmp( name, list[i] ) == 0 )
			return true;
	}
	return false;
}

bool WeaponIsPistol()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kPistolNames, kPistolCount );
}

bool WeaponIsSniper()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kSniperNames, kSniperCount );
}

bool WeaponAllowsAssist()
{
	if( Cv( c_weaponfilter, 1.0f ) == 0.0f || g_weaponName[0] == '\0' )
		return true;
	return !NameInList( g_weaponName, kNonGunNames, kNonGunCount );
}

bool HitGroupsConfigured()
{
	return kHitGroupHead != kUnsetId && kHitGroupChest != kUnsetId && kHitGroupStomach != kUnsetId;
}

// Bone-derived aim point for one player, or false if missing, invalid or older than
// kHitboxMaxAge. slot: 0 head, 1 chest, 2 stomach.
bool GetHitboxPoint( int entIndex, int slot, float now, float out[3] )
{
	if( entIndex < 1 || entIndex > MAX_PLAYERS || slot < 0 || slot > 2 )
		return false;
	const HitboxSnapshot &s = g_hitboxes[entIndex];
	if( !s.valid[slot] )
		return false;
	const float age = now - s.time;
	if( !std::isfinite( age ) || age < 0.0f || age > kHitboxMaxAge )
		return false;
	if( !AimMath::IsFinite3( s.pos[slot] ) )
		return false;
	out[0] = s.pos[slot][0];
	out[1] = s.pos[slot][1];
	out[2] = s.pos[slot][2];
	return true;
}

// Fills pts with the points to try on one player, best first: the bone point when there is
// one, then the preferred height, then other heights ordered by how close they are to it,
// then the same heights shifted a little to each side (for a target peeking around a
// corner). With a bone point and multi off, only the bone point is used.
// Returns the number of points.
int BuildAimPoints( const cl_entity_t *ent, const float eye[3], float prefHeight, float zMin, float zMax, bool multi, const float *bonePoint, float pts[][3], int maxPts )
{
	static const float kHeights[] = { 0.88f, 0.78f, 0.68f, 0.55f, 0.42f, 0.28f, 0.12f };
	const int nh = (int)( sizeof( kHeights ) / sizeof( kHeights[0] ) );

	int count = 0;
	if( bonePoint && maxPts > 0 )
	{
		pts[count][0] = bonePoint[0];
		pts[count][1] = bonePoint[1];
		pts[count][2] = bonePoint[2];
		count++;
		if( !multi )
			return count;
	}

	float order[1 + 7];
	int n = 0;
	order[n++] = prefHeight;
	if( multi )
	{
		bool used[7] = { false, false, false, false, false, false, false };
		for( int k = 0; k < nh; k++ )
		{
			int bestJ = -1;
			float bestD = 1000.0f;
			for( int j = 0; j < nh; j++ )
			{
				if( used[j] )
					continue;
				const float d = kHeights[j] > prefHeight ? kHeights[j] - prefHeight : prefHeight - kHeights[j];
				if( d < bestD )
				{
					bestD = d;
					bestJ = j;
				}
			}
			if( bestJ < 0 )
				break;
			used[bestJ] = true;
			if( bestD >= 0.04f ) // skip near duplicates of the preferred height
				order[n++] = kHeights[bestJ];
		}
	}

	for( int k = 0; k < n && count < maxPts; k++ )
	{
		pts[count][0] = ent->origin[0];
		pts[count][1] = ent->origin[1];
		pts[count][2] = ent->origin[2] + zMin + ( zMax - zMin ) * order[k];
		count++;
	}
	if( multi )
	{
		// Horizontal direction to the target, then the sideways direction.
		float dx = ent->origin[0] - eye[0], dy = ent->origin[1] - eye[1];
		const float len = std::sqrt( dx * dx + dy * dy );
		if( len > 1.0f )
		{
			const float sx = dy / len * 7.0f, sy = -dx / len * 7.0f;
			for( int side = -1; side <= 1; side += 2 )
			{
				for( int k = 0; k < n && count < maxPts; k++ )
				{
					pts[count][0] = ent->origin[0] + sx * side;
					pts[count][1] = ent->origin[1] + sy * side;
					pts[count][2] = ent->origin[2] + zMin + ( zMax - zMin ) * order[k];
					count++;
				}
			}
		}
	}
	return count;
}

void Reset()
{
	s.triggerOn = false;
	g_triggerPhase = 0;
	s.applied[0] = s.applied[1] = 0.0f;
	s.velocity[0] = s.velocity[1] = 0.0f;
	s.rcsLatched = false;
	s.haveLast = false;
	s.release = 0.0f;
	s.target = 0;
	s.lookScale = 1.0f;
}

struct Target
{
	int   index;
	float error[2];   // target minus where the gun points now, degrees
	float errorDeg;
	float distance;   // world units
};

bool GetEyePosition( cl_entity_t *me, float out[3] )
{
	float viewOfs[3] = { 0.0f, 0.0f, 0.0f };
	gEngfuncs.pEventAPI->EV_LocalPlayerViewheight( viewOfs );
	for( int i = 0; i < 3; i++ )
		out[i] = me->origin[i] + viewOfs[i];
	return AimMath::IsFinite3( out );
}

// A live player the assist may act on.
bool IsValidTarget( cl_entity_t *me, cl_entity_t *ent, int maxClients, bool teamCheck )
{
	if( !ent || ent == me || ent->index == me->index || !ent->player )
		return false;
	if( ent->index < 1 || ent->index > maxClients || ent->index > MAX_PLAYERS )
		return false;
	if( ent->curstate.messagenum < me->curstate.messagenum ) // stale
		return false;
	if( ent->curstate.modelindex == 0 || ( ent->curstate.effects & EF_NODRAW ) )
		return false;
	if( ent->curstate.spectator || ent->curstate.solid == SOLID_NOT )
		return false;
	const extra_player_info_t &info = g_PlayerExtraInfo[ent->index];
	if( info.dead )
		return false;
	if( teamCheck && MyTeamKnown( me ) )
	{
		if( info.teamnumber != TEAM_TERRORIST && info.teamnumber != TEAM_CT )
			return false;
		if( info.teamnumber == g_PlayerExtraInfo[me->index].teamnumber )
			return false;
	}
	return true;
}

bool IsVisible( const float eye[3], const float point[3], int targetIndex )
{
	pmtrace_t tr;
	float start[3] = { eye[0], eye[1], eye[2] };
	float end[3] = { point[0], point[1], point[2] };
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 ); // point hull
	gEngfuncs.pEventAPI->EV_PlayerTrace( start, end, PM_STUDIO_BOX, -1, &tr );
	return tr.fraction >= 1.0f || gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr ) == targetIndex;
}

bool EvaluateEntity( cl_entity_t *me, cl_entity_t *ent, const float eye[3], const float gunAngles[3],
	float punchDeg, bool preAim, Target &out )
{
	if( !IsValidTarget( me, ent, gEngfuncs.GetMaxClients(), Cv( c_teamcheck, 1.0f ) != 0.0f ) )
		return false;

	float zMin = ent->curstate.mins[2], zMax = ent->curstate.maxs[2];
	if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
	{
		zMax = ent->curstate.usehull == 1 ? kDuckHalf : kStandHalf;
		zMin = -zMax;
	}

	float point[3] = { ent->origin[0], ent->origin[1], ent->origin[2] };
	if( !AimMath::IsFinite3( point ) )
		return false;
	const float dx = point[0] - eye[0], dy = point[1] - eye[1], dz = point[2] - eye[2];
	out.distance = std::sqrt( dx * dx + dy * dy + dz * dz );
	const float range = preAim ? Cv( c_pre_range, 800.0f ) : Cv( c_range, 0.0f );
	if( range > 0.0f && out.distance > range )
		return false;

	const float chestBlend = AimMath::ChestBlend( punchDeg, out.distance,
		Cv( c_near, 500.0f ), Cv( c_far, 1500.0f ) );
	const float head = AimMath::Clamp( Cv( c_height, 0.85f ), 0.0f, 1.0f );
	const float chest = AimMath::Clamp( Cv( c_chest, 0.70f ), 0.0f, 1.0f );
	const float height = head + ( chest - head ) * chestBlend;

	// Real hitboxes when the renderer has drawn this player recently.
	float bone[3], chestBone[3];
	const float now = gEngfuncs.GetClientTime();
	const bool haveBone = Cv( c_usebones, 1.0f ) != 0.0f && GetHitboxPoint( ent->index, 0, now, bone );
	if( haveBone && GetHitboxPoint( ent->index, 1, now, chestBone ) )
	{
		for( int i = 0; i < 3; i++ )
			bone[i] += ( chestBone[i] - bone[i] ) * chestBlend;
	}

	float pts[kMaxPoints][3];
	const bool needVisible = Cv( c_visible, 1.0f ) != 0.0f;
	const int count = BuildAimPoints( ent, eye, height, zMin, zMax,
		needVisible && Cv( c_multipoint, 1.0f ) != 0.0f, haveBone ? bone : nullptr, pts, kMaxPoints );

	bool chosen = false;
	for( int k = 0; k < count && !chosen; k++ )
	{
		if( !AimMath::IsFinite3( pts[k] ) )
			continue;
		if( needVisible && !IsVisible( eye, pts[k], ent->index ) )
			continue;
		point[0] = pts[k][0];
		point[1] = pts[k][1];
		point[2] = pts[k][2];
		chosen = true;
	}
	if( !chosen )
		return false;

	float angles[3];
	if( !AimMath::DirectionToAngles( eye, point, angles ) )
		return false;
	out.index = ent->index;
	out.error[0] = AimMath::NormalizeAngle( angles[0] - gunAngles[0] );
	out.error[1] = AimMath::NormalizeAngle( angles[1] - gunAngles[1] );
	const float yawScaled = out.error[1] * std::cos( gunAngles[0] / AimMath::kRadToDeg );
	out.errorDeg = std::sqrt( out.error[0] * out.error[0] + yawScaled * yawScaled );

	// Wider cone up close, narrower far away.
	const float baseFov = preAim ? Cv( c_pre_fov, 12.0f ) : Cv( c_fov, 10.0f );
	const float cone = baseFov * AimMath::Clamp( 600.0f / ( out.distance + 1.0f ), 0.5f, 2.0f );
	if( out.errorDeg > cone )
		return false;

	return true;
}

// Closest to the crosshair, but stays on the current target unless another is
// clearly closer, so it does not flip between two bots mid-spray.
bool FindTarget( cl_entity_t *me, const float eye[3], const float gunAngles[3], float punchDeg, bool preAim, Target &best )
{
	PlayerTraceScope traceScope( me ); // one trace setup for the whole scan

	const bool lockOn = Cv( c_lock, 1.0f ) != 0.0f;
	const float margin = AimMath::Clamp( Cv( c_lock_margin, 3.0f ), 0.0f, 45.0f );
	bool found = false, lockedFound = false;
	Target locked;
	const int maxClients = gEngfuncs.GetMaxClients();
	for( int i = 1; i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		Target t;
		if( !ent || !EvaluateEntity( me, ent, eye, gunAngles, punchDeg, preAim, t ) )
			continue;
		if( lockOn && t.index == s.target )
		{
			locked = t;
			lockedFound = true;
		}
		if( !found || t.errorDeg < best.errorDeg )
		{
			best = t;
			found = true;
		}
	}
	// Stay on the current target unless another is clearly closer.
	if( lockedFound && best.errorDeg >= locked.errorDeg - margin )
		best = locked;
	return found;
}

// True if a shot from the eye along shotAngles (command angles + recoil punch) hits a valid
// enemy player within aim_range. The trace uses the same studio box flag as IsVisible, so
// it hits the player's box, not the exact model.
bool ShotHitsEnemy( cl_entity_t *me, const float eye[3], const float shotAngles[3] )
{
	const float range = Cv( c_range, 0.0f );
	const float reach = range > 0.0f ? range : kTriggerReach;
	float fwd[3];
	AimMath::AngleToForward( shotAngles, fwd );
	float end[3] = { eye[0] + fwd[0] * reach, eye[1] + fwd[1] * reach, eye[2] + fwd[2] * reach };
	if( !AimMath::IsFinite3( end ) )
		return false;

	pmtrace_t tr;
	PlayerTraceScope traceScope( me );
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 ); // point hull
	gEngfuncs.pEventAPI->EV_PlayerTrace( const_cast<float *>( eye ), end, PM_STUDIO_BOX, -1, &tr );
	if( tr.fraction >= 1.0f )
		return false;

	const int maxClients = gEngfuncs.GetMaxClients();
	const int idx = gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr );
	if( idx < 1 || idx > maxClients )
		return false;
	return IsValidTarget( me, gEngfuncs.GetEntityByIndex( idx ), maxClients, Cv( c_teamcheck, 1.0f ) != 0.0f );
}

// aim_triggerbot: sets IN_ATTACK on the command while the shot direction is on an enemy.
// Pistols get the button every other command so they fire one shot per tap.
void ApplyTriggerbot( usercmd_s *cmd )
{
	if( Cv( c_triggerbot, 0.0f ) == 0.0f || !WeaponAllowsAssist() )
	{
		g_triggerPhase = 0;
		return;
	}
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	float eye[3];
	if( !me || !GetEyePosition( me, eye ) )
	{
		g_triggerPhase = 0;
		return;
	}

	const float *cmdAngles = (const float *)cmd->viewangles;
	const float shot[3] = { cmdAngles[0] + s.punch[0], AimMath::NormalizeAngle( cmdAngles[1] + s.punch[1] ), 0.0f };
	if( !AimMath::IsFinite3( shot ) || !ShotHitsEnemy( me, eye, shot ) )
	{
		g_triggerPhase = 0;
		return;
	}

	if( WeaponIsPistol() )
	{
		g_triggerPhase ^= 1;
		if( g_triggerPhase )
			cmd->buttons |= IN_ATTACK;
	}
	else
	{
		cmd->buttons |= IN_ATTACK;
	}
}
} // namespace

void AimAssist_Init()
{
	c_mode = CVAR_CREATE( "aim_mode", "0", FCVAR_ARCHIVE );
	c_fov = CVAR_CREATE( "aim_fov", "10", FCVAR_ARCHIVE );
	c_range = CVAR_CREATE( "aim_range", "0", FCVAR_ARCHIVE );
	c_time = CVAR_CREATE( "aim_time", "0.10", FCVAR_ARCHIVE );
	c_maxspeed = CVAR_CREATE( "aim_maxspeed", "120", FCVAR_ARCHIVE );
	c_height = CVAR_CREATE( "aim_height", "0.85", FCVAR_ARCHIVE );
	c_chest = CVAR_CREATE( "aim_chest", "0.70", FCVAR_ARCHIVE );
	c_zone = CVAR_CREATE( "aim_zone", "1.0", FCVAR_ARCHIVE );
	c_rcs = CVAR_CREATE( "aim_recoil", "1.0", FCVAR_ARCHIVE );
	c_userspeed = CVAR_CREATE( "aim_user_speed", "90", FCVAR_ARCHIVE );
	c_near = CVAR_CREATE( "aim_dist_near", "500", FCVAR_ARCHIVE );
	c_far = CVAR_CREATE( "aim_dist_far", "1500", FCVAR_ARCHIVE );
	c_pre = CVAR_CREATE( "aim_preaim", "1", FCVAR_ARCHIVE );
	c_pre_range = CVAR_CREATE( "aim_preaim_range", "800", FCVAR_ARCHIVE );
	c_pre_fov = CVAR_CREATE( "aim_preaim_fov", "12", FCVAR_ARCHIVE );
	c_pre_time = CVAR_CREATE( "aim_preaim_time", "0.35", FCVAR_ARCHIVE );
	c_pre_speed = CVAR_CREATE( "aim_preaim_speed", "12", FCVAR_ARCHIVE );
	c_pre_zone = CVAR_CREATE( "aim_preaim_zone", "0.4", FCVAR_ARCHIVE );
	c_teamcheck = CVAR_CREATE( "aim_teamcheck", "1", FCVAR_ARCHIVE );
	c_visible = CVAR_CREATE( "aim_visible", "1", FCVAR_ARCHIVE );
	c_friction = CVAR_CREATE( "aim_friction", "0", FCVAR_ARCHIVE );
	c_friction_min = CVAR_CREATE( "aim_friction_min", "0.6", FCVAR_ARCHIVE );
	c_usebones = CVAR_CREATE( "aim_usebones", "1", FCVAR_ARCHIVE );
	c_multipoint = CVAR_CREATE( "aim_multipoint", "1", FCVAR_ARCHIVE );
	c_weaponfilter = CVAR_CREATE( "aim_weaponfilter", "1", FCVAR_ARCHIVE );
	c_sniper = CVAR_CREATE( "aim_sniper", "1", FCVAR_ARCHIVE );
	c_lock = CVAR_CREATE( "aim_lock", "1", FCVAR_ARCHIVE );
	c_lock_margin = CVAR_CREATE( "aim_lock_margin", "3", FCVAR_ARCHIVE );
	c_triggerbot = CVAR_CREATE( "aim_triggerbot", "0", FCVAR_ARCHIVE );
	c_esp = CVAR_CREATE( "esp", "0", FCVAR_ARCHIVE );
	c_esp_name = CVAR_CREATE( "esp_name", "1", FCVAR_ARCHIVE );
	c_esp_dist = CVAR_CREATE( "esp_dist", "1", FCVAR_ARCHIVE );
	c_esp_team = CVAR_CREATE( "esp_team", "0", FCVAR_ARCHIVE );
	c_esp_range = CVAR_CREATE( "esp_range", "0", FCVAR_ARCHIVE );
	c_debug = CVAR_CREATE( "aim_debug", "0", FCVAR_ARCHIVE );
}

void AimAssist_SetPunch( const float *punchangle )
{
	for( int i = 0; i < 3; i++ )
	{
		const float v = punchangle ? punchangle[i] : 0.0f;
		s.punch[i] = std::isfinite( v ) ? AimMath::Clamp( v, -45.0f, 45.0f ) : 0.0f;
	}
}

namespace
{
void ApplyAim( float frametime, int active, usercmd_s *cmd )
{
	s.lookScale = 1.0f;
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !active || !cmd || !me || Cv( c_mode, 0.0f ) == 0.0f || CL_IsDead() || g_iUser1
		|| me->index < 1 || me->index > MAX_PLAYERS || !( frametime > 0.0f ) )
	{
		Reset();
		return;
	}

	float view[3] = { cmd->viewangles[0], cmd->viewangles[1], cmd->viewangles[2] };
	if( !AimMath::IsFinite3( view ) )
	{
		Reset();
		return;
	}

	// Whatever moved the view since last frame is the player.
	float userPitch = 0.0f, userYaw = 0.0f;
	if( s.haveLast )
	{
		userPitch = AimMath::NormalizeAngle( view[0] - s.lastOut[0] );
		userYaw = AimMath::NormalizeAngle( view[1] - s.lastOut[1] );
	}

	const bool shooting = ( cmd->buttons & IN_ATTACK ) != 0 || s.triggerOn
		|| ( Cv( c_sniper, 1.0f ) != 0.0f && WeaponIsSniper() );
	const float punchDeg = std::sqrt( s.punch[0] * s.punch[0] + s.punch[1] * s.punch[1] );

	float eye[3];
	const bool haveEye = GetEyePosition( me, eye );

	// Recoil: cancel the change in kick directly, with no smoothing, so the
	// screen does not bounce. Follows the kick back down to zero afterwards.
	if( shooting && s.target )
		s.rcsLatched = true;
	else if( !shooting && punchDeg < 0.05f )
		s.rcsLatched = false;
	const float rcs = s.rcsLatched ? AimMath::Clamp( Cv( c_rcs, 1.0f ), 0.0f, 1.0f ) : 0.0f;
	for( int i = 0; i < 2; i++ )
	{
		const float want = s.punch[i] * rcs;
		view[i] -= want - s.applied[i];
		s.applied[i] = want;
	}

	// Bullets and the rendered view both follow view + punch.
	const float gun[3] = { view[0] + s.punch[0], view[1] + s.punch[1], 0.0f };

	// Two separate behaviours: the assist while shooting, and a slow pre-aim
	// before that. They share nothing but the target search.
	const bool preAim = !shooting;
	const bool wanted = WeaponAllowsAssist() && ( shooting || Cv( c_pre, 1.0f ) != 0.0f );

	Target target;
	const bool found = wanted && haveEye && FindTarget( me, eye, gun, punchDeg, preAim, target );
	if( !found || target.index != s.target || preAim != s.wasPreAim )
		s.velocity[0] = s.velocity[1] = 0.0f;
	s.target = found ? target.index : 0;
	s.wasPreAim = preAim;

	// Swiping away from the target releases the assist; it eases back after.
	const float userSpeed = std::sqrt( userPitch * userPitch + userYaw * userYaw ) / frametime;
	float taken = AimMath::Clamp( userSpeed / AimMath::Clamp( Cv( c_userspeed, 90.0f ), 1.0f, 2000.0f ), 0.0f, 1.0f );
	if( found && userPitch * target.error[0] + userYaw * target.error[1] > 0.0f )
		taken *= 0.3f; // moving toward the target: keep helping
	s.release = taken > s.release ? taken : AimMath::Clamp( s.release - frametime * 4.0f, taken, 1.0f );

	if( found )
	{
		const float zoneSize = preAim ? Cv( c_pre_zone, 0.4f ) : Cv( c_zone, 1.0f );
		const float zone = AimMath::AngularRadius( kHeadRadius, target.distance ) * AimMath::Clamp( zoneSize, 0.0f, 5.0f );
		const float smoothTime = preAim ? Cv( c_pre_time, 0.35f ) : Cv( c_time, 0.10f );
		const float speedCap = preAim ? Cv( c_pre_speed, 12.0f ) : Cv( c_maxspeed, 120.0f );
		const float weight = AimMath::ZoneWeight( target.errorDeg, zone ) * ( 1.0f - s.release );
		const float maxStep = AimMath::Clamp( speedCap, 1.0f, 2000.0f ) * frametime;

		for( int i = 0; i < 2; i++ )
		{
			s.velocity[i] *= 1.0f - s.release; // no coasting against a swipe
			float step = AimMath::SpringStep( target.error[i] * weight, s.velocity[i], smoothTime, frametime );
			view[i] += AimMath::Clamp( step, -maxStep, maxStep );
		}

		if( Cv( c_friction, 0.0f ) != 0.0f && target.errorDeg < zone * 3.0f )
			s.lookScale = AimMath::Clamp( Cv( c_friction_min, 0.6f ), 0.1f, 1.0f );
	}

	view[0] = AimMath::Clamp( view[0], -AimMath::kMaxPitch, AimMath::kMaxPitch );
	view[1] = AimMath::NormalizeAngle( view[1] );
	s.lastOut[0] = view[0];
	s.lastOut[1] = view[1];
	s.haveLast = true;

	cmd->viewangles[0] = view[0];
	cmd->viewangles[1] = view[1];
	gEngfuncs.SetViewAngles( view );
}

} // namespace

void AimAssist_PostCreateMove( float frametime, int active, usercmd_s *cmd )
{
	ApplyAim( frametime, active, cmd );

	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !active || !cmd || !me || CL_IsDead() || g_iUser1
		|| me->index < 1 || me->index > MAX_PLAYERS )
	{
		s.triggerOn = false;
		g_triggerPhase = 0;
		return;
	}
	const bool held = ( cmd->buttons & IN_ATTACK ) != 0;
	ApplyTriggerbot( cmd );
	s.triggerOn = !held && ( ( cmd->buttons & IN_ATTACK ) != 0 || g_triggerPhase != 0 );
}

float AimAssist_LookScale()
{
	return s.lookScale;
}

void AimAssist_SetWeapon( const char *classname )
{
	if( !classname || classname[0] == '\0' || std::strlen( classname ) >= sizeof( g_weaponName ) )
	{
		g_weaponName[0] = '\0';
		return;
	}
	if( Cv( c_debug, 0.0f ) != 0.0f && std::strcmp( classname, g_weaponName ) != 0 )
	{
		char text[128];
		snprintf( text, sizeof( text ), "aim: weapon %s (%s)\n", classname, NameInList( classname, kNonGunNames, kNonGunCount ) ? "not a gun" : "gun" );
		gEngfuncs.pfnConsolePrint( text );
	}
	snprintf( g_weaponName, sizeof( g_weaponName ), "%s", classname );
}
