#include "special.h"
#include "occasions.h"      // OCC_SLOT_MAX - one marker per occasion slot
#include "ntp.h"            // the dev date, which must not spend a real moment
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "special";

#define NS   "spec"
#define KEY  "heard"

// {rule, span} per occasion slot. span 0 means "nothing recorded": day zero of
// the civil calendar is 1970-01-01, which no occasion can be on - occasions
// carry a real date or they are not in a window at all.
typedef struct {
    int32_t  span;
    uint32_t rule;
} mark_t;

static mark_t s_mark[OCC_SLOT_MAX];
static bool   s_loaded;

// A blob whose length is checked on read, like every other record here: a
// device upgraded into a bigger OCC_SLOT_MAX must not read a short blob as if
// the tail of it were markers. A mismatch means "nothing heard", which costs
// one repeated special and is the direction that errs toward being heard.
void special_init(void)
{
    memset(s_mark, 0, sizeof(s_mark));
    s_loaded = true;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;   // never written yet
    size_t len = sizeof(s_mark);
    esp_err_t err = nvs_get_blob(h, KEY, s_mark, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(s_mark)) {
        if (err == ESP_OK)
            ESP_LOGW(TAG, "marker record is %u bytes, not %u - starting clean",
                     (unsigned)len, (unsigned)sizeof(s_mark));
        memset(s_mark, 0, sizeof(s_mark));
        return;
    }

    int n = 0;
    for (int i = 0; i < OCC_SLOT_MAX; i++) if (s_mark[i].span) n++;
    if (n) ESP_LOGI(TAG, "%d special(s) already heard", n);
}

static void save(void)
{
    // A dev date is somebody asking "what would it do on the 3rd of January".
    // Answering that must not leave a household's real moment spent, so the
    // marker lives in RAM for as long as the pretend date does and goes away
    // with the next reboot.
    if (ntp_dev_date_get(NULL, 0, NULL)) {
        ESP_LOGI(TAG, "dev date: remembered in RAM only");
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, KEY, s_mark, sizeof(s_mark));
    nvs_commit(h);
    nvs_close(h);
}

static bool in_range(int slot) { return slot >= 0 && slot < OCC_SLOT_MAX; }

bool special_is_heard(int slot, int32_t span, uint32_t rule)
{
    if (!in_range(slot) || !span || !rule) return false;
    if (!s_loaded) special_init();
    return s_mark[slot].span == span && s_mark[slot].rule == rule;
}

void special_mark_heard(int slot, int32_t span, uint32_t rule)
{
    if (!in_range(slot) || !span || !rule) return;
    if (!s_loaded) special_init();
    if (s_mark[slot].span == span && s_mark[slot].rule == rule) return;   // no churn

    s_mark[slot].span = span;
    s_mark[slot].rule = rule;
    ESP_LOGI(TAG, "heard: slot %d, rule %08x, span %ld",
             slot, (unsigned)rule, (long)span);
    save();
}

bool special_marker(int slot, int32_t *span_out, uint32_t *rule_out)
{
    if (!in_range(slot)) return false;
    if (!s_loaded) special_init();
    if (span_out) *span_out = s_mark[slot].span;
    if (rule_out) *rule_out = s_mark[slot].rule;
    return s_mark[slot].span != 0;
}

void special_forget_all(void)
{
    memset(s_mark, 0, sizeof(s_mark));
    s_loaded = true;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, KEY);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "every special is owed again");
}

// ---------------------------------------------------------------------------
// The arithmetic, asserted. Runs against the real table and puts back what it
// found, so `selftest` on a live device does not spend or un-spend anything.
// ---------------------------------------------------------------------------
void special_selftest(int *pass, int *total)
{
    #define CHK(label, cond) do { (*total)++; bool _ok = (cond); \
        printf("  spec   %-32s -> %s\n", (label), _ok ? "ok" : "FAIL"); \
        if (_ok) (*pass)++; } while (0)

    mark_t saved[OCC_SLOT_MAX];
    bool   was_loaded = s_loaded;
    memcpy(saved, s_mark, sizeof(saved));
    memset(s_mark, 0, sizeof(s_mark));
    s_loaded = true;

    const int32_t  SPAN = 20748;      // an ordinary day number
    const uint32_t RULE = 0x00010007;

    CHK("nothing is heard to start with", !special_is_heard(3, SPAN, RULE));

    s_mark[3].span = SPAN; s_mark[3].rule = RULE;     // mark without persisting
    CHK("the same rule in the same span", special_is_heard(3, SPAN, RULE));
    CHK("next year re-arms it",          !special_is_heard(3, SPAN + 365, RULE));
    CHK("a moved date re-arms it",       !special_is_heard(3, SPAN + 1, RULE));
    CHK("a republished rule re-arms it", !special_is_heard(3, SPAN, RULE + 1));
    CHK("another occasion is its own",   !special_is_heard(4, SPAN, RULE));

    CHK("slot below the table",  !special_is_heard(-1, SPAN, RULE));
    CHK("slot past the table",   !special_is_heard(OCC_SLOT_MAX, SPAN, RULE));
    // A zero span or rule is "I could not work out which special this is", and
    // must never read as heard - that would silence a line nobody got.
    CHK("no span is not heard",  !special_is_heard(3, 0, RULE));
    CHK("no rule is not heard",  !special_is_heard(3, SPAN, 0));

    int32_t  sp = 0;
    uint32_t ru = 0;
    CHK("the marker reads back",  special_marker(3, &sp, &ru) && sp == SPAN && ru == RULE);
    CHK("an empty slot has none", !special_marker(5, NULL, NULL));

    memcpy(s_mark, saved, sizeof(s_mark));
    s_loaded = was_loaded;
    #undef CHK
}
