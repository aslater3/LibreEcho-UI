#ifndef LE_SOFT_SYNC_H
#define LE_SOFT_SYNC_H

/*
 * How the Sendspin player closes small sync errors (docs/API.md, PUT
 * /api/v1/sendspin/soft-sync). The names are the same in sendspind's option, on
 * the control sockets, in the stored choice and in the API.
 */

#include <stddef.h>
#include <string.h>

static const char *const le_soft_sync_names[] = { "continuous", "whole_frame" };

#define LE_SOFT_SYNC_COUNT (sizeof(le_soft_sync_names) / sizeof(le_soft_sync_names[0]))

/* A method or a set of them as bits: 1 << position in le_soft_sync_names. */
#define LE_SOFT_SYNC_CONTINUOUS 1
#define LE_SOFT_SYNC_WHOLE_FRAME 2

/* airplayd's error when the player has the new choice but did not confirm it. */
#define LE_SOFT_SYNC_UNCONFIRMED \
    "soft sync method stored, but not confirmed by the Sendspin player"

/* Position in le_soft_sync_names, -1 for any other text. */
static inline int le_soft_sync_index(const char *name)
{
    size_t i;

    for (i = 0; i < LE_SOFT_SYNC_COUNT; ++i)
        if (!strcmp(name, le_soft_sync_names[i]))
            return (int)i;
    return -1;
}

/* The name of one bit, NULL for anything else, and the bit of a name, 0 for any other. */
static inline const char *le_soft_sync_name(int method)
{
    size_t i;

    for (i = 0; i < LE_SOFT_SYNC_COUNT; ++i)
        if (method == 1 << i)
            return le_soft_sync_names[i];
    return NULL;
}

static inline int le_soft_sync_method(const char *name)
{
    int i = le_soft_sync_index(name);

    return i < 0 ? 0 : 1 << i;
}

#endif /* LE_SOFT_SYNC_H */
