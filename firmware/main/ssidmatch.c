// ssidmatch.c - see ssidmatch.h.
#include "ssidmatch.h"
#include <ctype.h>
#include <string.h>

// Equal ignoring case, and ignoring spaces around `typed` only (the on-air
// name is the authority, spaces and all).
static int loose_eq(const char *typed, const char *air)
{
    while (*typed == ' ') typed++;
    size_t len = strlen(typed);
    while (len && typed[len - 1] == ' ') len--;
    if (len == 0 || strlen(air) != len) return 0;
    for (size_t i = 0; i < len; i++)
        if (tolower((unsigned char)typed[i]) != tolower((unsigned char)air[i])) return 0;
    return 1;
}

const char *ssid_pick(const char *typed, const char *const *seen, int n)
{
    if (!typed || !typed[0] || !seen) return NULL;

    for (int i = 0; i < n; i++)
        if (seen[i] && seen[i][0] && strcmp(seen[i], typed) == 0) return seen[i];

    const char *found = NULL;
    for (int i = 0; i < n; i++) {
        if (!seen[i] || !seen[i][0] || !loose_eq(typed, seen[i])) continue;
        if (found && strcmp(found, seen[i]) != 0) return NULL;   // two candidates: don't guess
        found = seen[i];
    }
    return found;
}
