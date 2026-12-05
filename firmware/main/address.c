#include "address.h"
#include <string.h>
#include <stdio.h>
#include "nvs.h"
#include "esp_random.h"
#include "esp_log.h"

static const char *TAG = "address";

// A SECOND namespace keyed by the person's slug, which is the thing person.c's
// header said would be needed the moment a second per-person fact arrived. Not
// a prefix in "ppl": the slug already fills an NVS key, so "a<slug>" would not
// fit. Namespaces are cheap; key space is not.
#define NS "addr"

// One blob per person holding the whole list, rather than one blob per address.
// The list is read entire on every tap that says a name, it is never partially
// updated, and eight of them is 8 * 68 bytes - so splitting it would buy an
// extra NVS lookup per address and cost the ability to rewrite the set atomically.
typedef struct {
    uint8_t   count;
    uint8_t   _pad[3];
    address_t a[ADDR_MAX];
} addr_set_t;

// ADDRESSES ARE THE ONE STORED THING HERE THAT CANNOT SIMPLY BE APPENDED TO.
//
// Everywhere else - an occasion, a person, a feed, a card - one record is one
// blob, so a field added at the end lands past what an older record contains
// and the length-tolerant read below hands back a zero. That is the project's
// whole append rule, and it does not hold here: an address is an ELEMENT OF AN
// ARRAY. Widen address_t, or raise ADDR_MAX, and every element after the first
// moves. set_load() would copy the overlap without complaint, the per-element
// clamps below would tidy the strings, and the result would be a list of
// plausible-looking nicknames assembled out of the wrong bytes - somebody's
// name in the clip field, a weight read out of the middle of a word.
//
// So the size is nailed down. Changing it is a build error, and the fix is a
// migration - read the old shape, rewrite it - not an append.
_Static_assert(sizeof(address_t) == 68,
               "address_t is an array element: growing it re-aligns every "
               "stored address after the first. Migrate, do not append.");

#define ADDR_READ_MAX (sizeof(addr_set_t) + 64)

static bool set_load(const char *person, addr_set_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!person || !person[0]) return false;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;

    uint8_t buf[ADDR_READ_MAX];
    size_t  sz = sizeof(buf);
    esp_err_t r = nvs_get_blob(h, person, buf, &sz);
    nvs_close(h);
    if (r != ESP_OK || sz == 0) return false;

    memcpy(out, buf, (sz < sizeof(*out)) ? sz : sizeof(*out));
    if (out->count > ADDR_MAX) out->count = ADDR_MAX;   // stored input, not a promise
    for (int i = 0; i < out->count; i++) {
        out->a[i].voice[THEME_ID_LEN - 1] = '\0';
        out->a[i].text[ADDR_TEXT_LEN - 1] = '\0';
        out->a[i].clip[ADDR_CLIP_LEN - 1] = '\0';
    }
    return true;
}

static esp_err_t set_save(const char *person, const addr_set_t *s)
{
    nvs_handle_t h;
    esp_err_t r = nvs_open(NS, NVS_READWRITE, &h);
    if (r != ESP_OK) return r;

    // An empty list is ERASED rather than stored as count 0, so "nobody has set
    // any up" is one state instead of two that every reader would have to treat
    // alike and one of them eventually would not.
    if (s->count == 0) {
        r = nvs_erase_key(h, person);
        if (r == ESP_ERR_NVS_NOT_FOUND) r = ESP_OK;
    } else {
        r = nvs_set_blob(h, person, s, sizeof(*s));
    }
    if (r == ESP_OK) r = nvs_commit(h);
    nvs_close(h);
    return r;
}

int addr_list(const char *person, address_t *out, int max)
{
    addr_set_t s;
    if (!set_load(person, &s)) return 0;
    int n = (s.count < max) ? s.count : max;
    if (out) memcpy(out, s.a, (size_t)n * sizeof(address_t));
    return n;
}

esp_err_t addr_add(const char *person, const address_t *a)
{
    if (!person || !person[0] || !a || !a->clip[0]) return ESP_ERR_INVALID_ARG;

    addr_set_t s;
    set_load(person, &s);                       // absent = empty, which is fine
    if (s.count >= ADDR_MAX) return ESP_ERR_NO_MEM;

    // Two rows with the same clip and form would split one name's weight
    // between them and look, from the outside, like the rotation is broken.
    for (int i = 0; i < s.count; i++)
        if (s.a[i].form == a->form && strcmp(s.a[i].clip, a->clip) == 0)
            return ESP_ERR_INVALID_STATE;

    s.a[s.count] = *a;
    if (s.a[s.count].weight == 0 && a->weight == 0) s.a[s.count].weight = 1;
    s.count++;
    return set_save(person, &s);
}

esp_err_t addr_del(const char *person, int index)
{
    addr_set_t s;
    if (!set_load(person, &s)) return ESP_ERR_NVS_NOT_FOUND;
    if (index < 0 || index >= s.count) return ESP_ERR_INVALID_ARG;

    for (int i = index; i + 1 < s.count; i++) s.a[i] = s.a[i + 1];
    s.count--;
    return set_save(person, &s);
}

esp_err_t addr_clear(const char *person)
{
    addr_set_t s;
    memset(&s, 0, sizeof(s));
    return set_save(person, &s);
}

// --- rotation ---------------------------------------------------------------
// RAM only, and deliberately: this changes on every tap that says a name, and
// writing NVS that often would spend flash endurance on a fact whose entire
// value expires in a few seconds. countdown.c makes the same call for its
// cheeky slot, for the same reason. A reboot forgets which name was last used,
// and the cost of that is one possible repeat.
#define ROT_MAX 8
static struct {
    char    person[PERSON_ID_LEN];
    uint8_t last[2];                 // index+1 per form; 0 = nothing yet
} s_rot[ROT_MAX];
static int s_rot_n = 0;

static uint8_t *rot_slot(const char *person, uint8_t form)
{
    if (form > ADDR_POSSESSIVE) form = ADDR_VOCATIVE;
    for (int i = 0; i < s_rot_n; i++)
        if (strcmp(s_rot[i].person, person) == 0) return &s_rot[i].last[form];

    if (s_rot_n < ROT_MAX) {
        snprintf(s_rot[s_rot_n].person, PERSON_ID_LEN, "%s", person);
        s_rot[s_rot_n].last[0] = s_rot[s_rot_n].last[1] = 0;
        return &s_rot[s_rot_n++].last[form];
    }
    // More than eight people tapped since boot. The ninth rotates as though it
    // has no history, which is a repeat now and then - not a failure.
    return NULL;
}

bool addr_pick(const char *person, const char *voice, uint8_t form,
               char *clip, size_t sz)
{
    if (!clip || sz == 0) return false;
    clip[0] = '\0';

    addr_set_t s;
    if (!set_load(person, &s) || s.count == 0) return false;

    int      cand[ADDR_MAX], nc = 0;
    uint32_t total = 0;

    for (int i = 0; i < s.count; i++) {
        if (s.a[i].form != form) continue;
        if (s.a[i].weight == 0) continue;                   // rested, not deleted
        // Empty voice matches anything, which is every address in v2. A stored
        // voice must match the one asking, so a Cake Fairy pack cannot borrow
        // Walter's recording of somebody's nickname.
        if (s.a[i].voice[0] && voice && voice[0] &&
            strcmp(s.a[i].voice, voice) != 0) continue;
        cand[nc++] = i;
        total += s.a[i].weight;
    }
    if (nc == 0 || total == 0) return false;

    uint8_t *last = rot_slot(person, form);
    int      skip = (last && *last) ? (*last - 1) : -1;

    // Drop the previous pick from the draw, but only while something else is
    // left. With one address the answer is that address, every time, and that
    // is correct rather than repetitive.
    if (nc > 1 && skip >= 0) {
        for (int i = 0; i < nc; i++) {
            if (cand[i] != skip) continue;
            total -= s.a[skip].weight;
            cand[i] = cand[--nc];
            break;
        }
    }
    if (nc == 0 || total == 0) return false;

    uint32_t roll = esp_random() % total;
    int chosen = cand[0];
    for (int i = 0; i < nc; i++) {
        uint32_t w = s.a[cand[i]].weight;
        if (roll < w) { chosen = cand[i]; break; }
        roll -= w;
    }

    if (last) *last = (uint8_t)(chosen + 1);
    snprintf(clip, sz, "%s", s.a[chosen].clip);
    ESP_LOGD(TAG, "%s/%s -> %s", person, form ? "poss" : "voc", clip);
    return clip[0] != '\0';
}
