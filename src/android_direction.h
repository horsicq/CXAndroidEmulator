/* SPDX-License-Identifier: MIT */
#ifndef CX_ANDROID_DIRECTION_H
#define CX_ANDROID_DIRECTION_H

static inline int android_locale_is_rtl(const char language[2])
{
    if (!language)
        return 0;

    switch (language[0] | 0x20) {
    case 'a':
        return (language[1] | 0x20) == 'r';
    case 'd':
        return (language[1] | 0x20) == 'v';
    case 'f':
        return (language[1] | 0x20) == 'a';
    case 'h':
        return (language[1] | 0x20) == 'e';
    case 'i':
        return (language[1] | 0x20) == 'w';
    case 'p':
        return (language[1] | 0x20) == 's';
    case 's':
        return (language[1] | 0x20) == 'd';
    case 'u':
        return (language[1] | 0x20) == 'g' || (language[1] | 0x20) == 'r';
    case 'y':
        return (language[1] | 0x20) == 'i';
    default:
        return 0;
    }
}

static inline unsigned android_resolve_horizontal_gravity(unsigned gravity, int rtl)
{
    const unsigned relative_horizontal_mask = 0x00800007u;
    const unsigned start = 0x00800003u;
    const unsigned end = 0x00800005u;
    unsigned horizontal = gravity & relative_horizontal_mask;

    if (horizontal == start || horizontal == end) {
        gravity &= ~relative_horizontal_mask;
        gravity |= (((horizontal == start) == !!rtl) ? 5u : 3u);
    }
    return gravity;
}

#endif
