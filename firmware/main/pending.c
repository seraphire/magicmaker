#include "pending.h"
#include "esp_log.h"

static const char *TAG = "pending";

// One word of RAM. Read on every idle frame, written rarely, and never from an
// ISR - the LED task and whatever raises a reason both run in ordinary tasks,
// so a plain unsigned is enough and a mutex would be ceremony.
static unsigned s_mask = 0;

static const char *name_of(pending_src_t s)
{
    switch (s) {
        case PENDING_NEEDHELP:  return "needhelp";
        case PENDING_MILESTONE: return "milestone";
        default:                return "?";
    }
}

void pending_set(pending_src_t src)
{
    if (src < 0 || src >= PENDING_SOURCE_MAX) return;
    unsigned bit = 1u << src;
    if (s_mask & bit) return;                 // already up: no log, no churn
    s_mask |= bit;
    ESP_LOGI(TAG, "pending: %s", name_of(src));
}

void pending_clear(pending_src_t src)
{
    if (src < 0 || src >= PENDING_SOURCE_MAX) return;
    unsigned bit = 1u << src;
    if (!(s_mask & bit)) return;
    s_mask &= ~bit;
    ESP_LOGI(TAG, "cleared: %s%s", name_of(src), s_mask ? "" : " (nothing pending)");
}

bool     pending_any(void)                  { return s_mask != 0; }
bool     pending_is_set(pending_src_t src)  { return (src >= 0 && src < PENDING_SOURCE_MAX)
                                                     && (s_mask & (1u << src)); }
unsigned pending_mask(void)                 { return s_mask; }
