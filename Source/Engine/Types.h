#pragma once

#define _pi 3.14159f

#define _entity_null_value 0xFFFFFF

typedef unsigned int entityid;

// ---------------------------------------------------------------------------
// Prop script handles
//
// Props are not ECS entities, but their scripts use the same hooks, which carry
// an "entity id". A prop is handed its id with this bit set so the two spaces
// can never be confused: entity ids stay below _entity_null_value, so an
// entity:: binding called with a prop handle resolves to the null entity and
// logs, instead of silently operating on entity <propId>.
// ---------------------------------------------------------------------------
#define _prop_handle_bit 0x01000000u

inline bool isPropHandle(unsigned int handle)
{
    return (handle & _prop_handle_bit) != 0u;
}

inline unsigned int propHandleFromId(unsigned int propId)
{
    return propId | _prop_handle_bit;
}

inline unsigned int propIdFromHandle(unsigned int handle)
{
    return handle & ~_prop_handle_bit;
}
