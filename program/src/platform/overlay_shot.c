#include "platform/overlay_shot.h"

#include "ui/choice_page.h"
#include "ui/overlay.h"
#include "ui/ui_prompts.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const ovs_fixture *FX;

static const char *find(const char *const *list, const char *source)
{
    size_t n = strlen(source);
    for (; list && *list; list++)
        if (strncmp(*list, source, n) == 0 && (*list)[n] == '=') return *list + n + 1;
    return NULL;
}

static int fx_list(void *user, const char *source, int player, ov_choice *out, int cap)
{
    const char *s = find(FX->lists, source);
    int n = 0;
    (void)user;
    if (strcmp(source, "input_devices") == 0 && !s) {
        if (player == 0) { snprintf(out[n].label, sizeof out[n].label, "Keyboard and controller"); snprintf(out[n].value, sizeof out[n].value, "auto"); n++; }
        snprintf(out[n].label, sizeof out[n].label, "Keyboard");
        snprintf(out[n].value, sizeof out[n].value, "keyboard");
        n++;
        for (int i = 0; FX->pads && FX->pads[i] && n < cap - 1; i++, n++) {
            const char *bar = strchr(FX->pads[i], '|');
            snprintf(out[n].label, sizeof out[n].label, "%.*s", (int)(bar ? bar - FX->pads[i] : (long)strlen(FX->pads[i])), FX->pads[i]);
            snprintf(out[n].value, sizeof out[n].value, "pad:%d", i);
        }
        snprintf(out[n].label, sizeof out[n].label, "None");
        snprintf(out[n].value, sizeof out[n].value, "none");
        return n + 1;
    }
    while (s && *s && n < cap) {
        size_t len = strcspn(s, ";"), bar = strcspn(s, "|");
        if (bar > len) bar = len;
        snprintf(out[n].label, sizeof out[n].label, "%.*s", (int)bar, s);
        if (bar < len) snprintf(out[n].value, sizeof out[n].value, "%.*s", (int)(len - bar - 1), s + bar + 1);
        else snprintf(out[n].value, sizeof out[n].value, "%.*s", (int)bar, s);
        n++;
        s += len + (s[len] == ';');
    }
    return n;
}

static bool fx_text(void *user, const char *source, char *out, size_t cap)
{
    const char *s = find(FX->texts, source);
    (void)user;
    if (!s) return false;
    /* "\t" in a fixture stands for the tab between a count and its details */
    snprintf(out, cap, "%s", s);
    for (char *p = out; (p = strstr(p, "\\t")) != NULL;) { *p = '\t'; memmove(p + 1, p + 2, strlen(p + 2) + 1); }
    return true;
}

static bool fx_has_action(void *user, const char *action)
{
    (void)user;
    (void)action;
    return true;
}

static int fx_family(void *user, int player)
{
    overlay *o = user;
    char key[32];
    const char *v;
    snprintf(key, sizeof key, "p%d_device", player + 1);
    v = overlay_value(o, key);
    if (strncmp(v, "pad:", 4) == 0) {
        int i = atoi(v + 4), n = 0;
        while (FX->pads && FX->pads[n]) n++;
        if (i >= 0 && i < n) {
            const char *bar = strchr(FX->pads[i], '|');
            return bar ? uip_family_from_id(bar + 1) : UIP_FAMILY_XBOX;
        }
    }
    return -1;
}

/* A page of choices as the window shows it: the dim over the game's picture, then the panel. */
static int page_shot(const overlay *o, const ov_def *def, canvas *c, const char *heading, const char *msg,
                     const char *choices, int first, bool numbered, float mx, float my)
{
    static choice_list cl;
    static choice_page p;
    ov_layer l;
    canvas panel;
    memset(&cl, 0, sizeof cl);
    snprintf(cl.heading, sizeof cl.heading, "%s", heading);
    if (msg) {   /* "\\n" in an argument starts a line */
        size_t n = 0;
        for (const char *q = msg; *q && n + 1 < sizeof cl.message; q++) {
            if (q[0] == '\\' && q[1] == 'n') {
                cl.message[n++] = '\n';
                q++;
            } else {
                cl.message[n++] = *q;
            }
        }
        cl.message[n] = 0;
    }
    for (const char *q = choices ? choices : "OK"; *q && cl.count < CHOICE_MAX;) {
        const char *end = strchr(q, ';'), *bar;
        size_t len = end ? (size_t)(end - q) : strlen(q);
        bar = memchr(q, '|', len);
        if (bar) {
            snprintf(cl.title[cl.count], sizeof cl.title[0], "%.*s", (int)(bar - q), q);
            snprintf(cl.text[cl.count], sizeof cl.text[0], "%.*s", (int)(len - (size_t)(bar - q) - 1), bar + 1);
        } else {
            snprintf(cl.title[cl.count], sizeof cl.title[0], "%.*s", (int)len, q);
        }
        cl.count++;
        q += len + (end ? 1 : 0);
    }
    cl.numbered = numbered;
    cl.first = first;
    cl.back = CHOICE_CLOSED;
    choice_page_open(&p, &cl);
    snprintf(p.initials, sizeof p.initials, "%s", def->initials);
    snprintf(p.game, sizeof p.game, "%s", def->game);
    snprintf(p.title, sizeof p.title, "%s", def->title);
    p.family = o->family;
    p.pad_ok = UIP_PAD_SOUTH;
    p.pad_back = UIP_PAD_EAST;
    if (mx >= 0) choice_page_mouse(&p, c->w, c->h, mx, my, true, false, 0);
    choice_page_layer(&p, c->w, c->h, &l);
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) canvas_blend(c, x, y, ui_rgba(l.dim_r, l.dim_g, l.dim_b, l.dim_a), 1);
    if (!canvas_init(&panel, l.w, l.h)) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }
    canvas_clear(&panel, ui_rgba(0, 0, 0, 0));
    choice_page_draw(&p, &panel, c->w, c->h);
    canvas_image(c, panel.px, panel.w, panel.h, (float)l.x, (float)l.y, (float)l.w, (float)l.h, 0, 1);
    canvas_free(&panel);
    return 0;
}

static void usage(void)
{
    printf("overlay-shot [options] --out <file.png>\n"
           "  --size WxH          the window (default 1920x1080; under 945x661 the compact layout)\n"
           "  --tab <id>          video, audio, controls, game, saves, recompilation, system\n"
           "  --device <family>   the prompts: keyboard, xbox, playstation, switch, steamdeck\n"
           "  --players N         players set up; --player N shows player N (from 1)\n"
           "  --focus <row id>    the focused row (player_chips, add_player: the chip strip)\n"
           "  --confirm <row id>  opens its confirmation\n"
           "  --dropdown <row id> opens a dropdown; --rebind <row id>:<0|1> waits for a binding\n"
           "  --set key=value     a setting, as in the ini (repeatable)\n"
           "  --bg RRGGBB         the game's picture behind (default 1a1d24)\n"
           "  --mouse <x>,<y>     the mouse over that pixel (hover)\n"
           "a page of choices over the game (ui/choice_page.h) instead of the overlay:\n"
           "  --page-message <t>  the message (\\n starts a line)\n"
           "  --page-choices <c>  \"title|second line;title;...\"\n"
           "  --page-heading <h>  after the title in the header (default Message)\n"
           "  --page-first N      the choice focused (from 1); --page-numbered 1 numbers the cards\n");
}

int ovs_run(const char *json, size_t len, const ovs_fixture *fx, int argc, char **argv)
{
    int w = 1920, h = 1080, tab = 0, family = UIP_FAMILY_KEYBOARD, player = 0, rc = 1;
    const char *out = NULL, *focus = NULL, *confirm = NULL, *dropdown = NULL, *rebind = NULL;
    unsigned bg = 0x1A1D24;
    float mx = -1, my = -1;
    char err[256];
    ov_def def;
    config cfg;
    overlay o;
    ov_host host;
    canvas c;
    SDL_Surface *surf;
    const char *page_msg = NULL, *page_choices = NULL, *page_heading = "Message";
    int page_first = 0;
    bool page_numbered = false;

    FX = fx;
    config_init(&cfg);
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(a, "--help") == 0) { usage(); config_free(&cfg); return 0; }
        if (!v) { fprintf(stderr, "%s needs a value\n", a); config_free(&cfg); return 2; }
        i++;
        if (strcmp(a, "--size") == 0) { if (sscanf(v, "%dx%d", &w, &h) != 2 || w < 64 || h < 64) { fprintf(stderr, "bad --size\n"); return 2; } }
        else if (strcmp(a, "--out") == 0) out = v;
        else if (strcmp(a, "--focus") == 0) focus = v;
        else if (strcmp(a, "--confirm") == 0) confirm = v;
        else if (strcmp(a, "--dropdown") == 0) dropdown = v;
        else if (strcmp(a, "--rebind") == 0) rebind = v;
        else if (strcmp(a, "--player") == 0) player = atoi(v) - 1;
        else if (strcmp(a, "--players") == 0) config_set(&cfg, "players", v);
        else if (strcmp(a, "--bg") == 0) bg = (unsigned)strtoul(v, NULL, 16);
        else if (strcmp(a, "--page-message") == 0) page_msg = v;
        else if (strcmp(a, "--page-choices") == 0) page_choices = v;
        else if (strcmp(a, "--page-heading") == 0) page_heading = v;
        else if (strcmp(a, "--page-first") == 0) page_first = atoi(v) - 1;
        else if (strcmp(a, "--page-numbered") == 0) page_numbered = atoi(v) != 0;
        else if (strcmp(a, "--mouse") == 0) {
            if (sscanf(v, "%f,%f", &mx, &my) != 2) { fprintf(stderr, "--mouse x,y\n"); config_free(&cfg); return 2; }
        }
        else if (strcmp(a, "--device") == 0) {
            if ((family = uip_family_from_id(v)) < 0) { fprintf(stderr, "unknown device %s\n", v); config_free(&cfg); return 2; }
        } else if (strcmp(a, "--tab") == 0) {
            for (tab = 0; tab < OV_TABS && strcmp(ov_tab_ids[tab], v) != 0; tab++) {}
            if (tab == OV_TABS) { fprintf(stderr, "unknown tab %s\n", v); config_free(&cfg); return 2; }
        } else if (strcmp(a, "--set") == 0) {
            char key[64];
            const char *eq = strchr(v, '=');
            if (!eq || (size_t)(eq - v) >= sizeof key) { fprintf(stderr, "--set key=value\n"); config_free(&cfg); return 2; }
            snprintf(key, sizeof key, "%.*s", (int)(eq - v), v);
            config_set(&cfg, key, eq + 1);
        } else {
            fprintf(stderr, "unknown option %s (overlay-shot --help)\n", a);
            config_free(&cfg);
            return 2;
        }
    }
    if (!out) { usage(); config_free(&cfg); return 2; }
    if (!ov_def_load(&def, json, len, err, sizeof err)) {
        fprintf(stderr, "overlay.json: %s\n", err);
        config_free(&cfg);
        return 1;
    }
    memset(&host, 0, sizeof host);
    host.user = &o;
    host.list = fx_list;
    host.text = fx_text;
    host.has_action = fx_has_action;
    host.device_family = fx_family;
    overlay_init(&o, &def, &host, &cfg);
    overlay_input_device(&o, family == UIP_FAMILY_KEYBOARD, family);
    overlay_goto(&o, tab, player, focus ? focus : confirm ? confirm : dropdown ? dropdown : NULL);
    if (rebind) {
        char id[48];
        int col = 0;
        const char *colon = strchr(rebind, ':');
        snprintf(id, sizeof id, "%.*s", (int)(colon ? colon - rebind : (long)strlen(rebind)), rebind);
        if (colon) col = atoi(colon + 1);
        overlay_goto(&o, tab, player, id);
        overlay_tick(&o, 1000);
        if (col) overlay_nav(&o, OVN_RIGHT);
        overlay_nav(&o, OVN_OK);
        overlay_tick(&o, 1000 + OV_REBIND_MS * 2 / 5);   /* part of the countdown gone */
    }
    if (confirm || dropdown) overlay_nav(&o, OVN_OK);
    if (!canvas_init(&c, w, h)) { fprintf(stderr, "out of memory\n"); goto done; }
    canvas_clear(&c, ui_hex(bg, 1));
    if (page_msg || page_choices) {
        if (page_shot(&o, &def, &c, page_heading, page_msg, page_choices, page_first, page_numbered, mx, my)) goto shot_done;
    } else {
        overlay_draw(&o, &c);
    }
    if (mx >= 0 && !(page_msg || page_choices)) {   /* the hit areas come from a first drawing */
        overlay_mouse_move(&o, mx, my);
        canvas_clear(&c, ui_hex(bg, 1));
        overlay_draw(&o, &c);
    }
    surf = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_ABGR8888, c.px, w * 4);   /* RGBA bytes */
    if (surf && SDL_SavePNG(surf, out)) {
        printf("%s: %dx%d, %s layout\n", out, w, h, o.compact ? "compact" : "full");
        rc = 0;
    } else {
        fprintf(stderr, "%s: %s\n", out, SDL_GetError());
    }
    SDL_DestroySurface(surf);
shot_done:
    canvas_free(&c);
done:
    overlay_free(&o);
    ov_def_free(&def);
    config_free(&cfg);
    return rc;
}
