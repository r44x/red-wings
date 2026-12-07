/* A page of choices a game asks for, drawn in the game window in the in-game overlay's look: the
   console's own screens a game calls up and waits on (a system message with Yes / No, a list of save
   slots). The design is Penguin Explosion's save-slot page (the Penpot board "Save Slots / Prinny 1 /
   Keyboard"): the overlay's panel and header, a card per choice, its footer hints; a message, when
   there is one, sits above the cards and the panel is only as tall as it needs.
   Logic and drawing only (no SDL): the overlay host (platform/overlay_host.h, ovh_page_*) shows it
   over the game, feeds it the keyboard, controllers and mouse, and hands back the answer. */
#ifndef RW_UI_CHOICE_PAGE_H
#define RW_UI_CHOICE_PAGE_H

#include "ui/overlay.h"
#include "ui/ui_canvas.h"

#include <stdbool.h>

#define CHOICE_MAX 32

/* What the game asks. */
typedef struct {
    char heading[64];                  /* after the game's title in the header: "Save Data", "Message" */
    char message[1024];                /* above the choices, may hold line breaks ("" : none) */
    int count;
    char title[CHOICE_MAX][96];        /* UTF-8 */
    char text[CHOICE_MAX][320];        /* a second line under the title ("" : none; line breaks are joined) */
    bool numbered;                     /* each card shows its number (a list of slots), else only its title */
    int first;                         /* the choice focused at first */
    int back;                          /* what Back (and the close button) answers: a choice, or CHOICE_CLOSED */
} choice_list;

/* choice_page_input's inputs */
enum { CHOICE_UP, CHOICE_DOWN, CHOICE_OK, CHOICE_BACK };

/* What choice_page_input returns besides a choice (0..count-1). */
enum { CHOICE_NONE = -2, CHOICE_CLOSED = -1 };

typedef struct {
    choice_list c;
    int sel;
    float scroll;             /* how far the list is scrolled (design units), so the chosen card stays in view */
    /* filled by the caller */
    char initials[8], game[128], title[96];   /* the header: the overlay's own */
    int family;               /* the prompts shown (UIP_FAMILY_*) */
    int pad_ok, pad_back;     /* the controller's buttons that choose and go back (UIP_PAD_*) */
    bool hover_close;         /* the mouse is over the close button */
    bool dirty;               /* drawn again only when something changed */
} choice_page;

void choice_page_open(choice_page *p, const choice_list *c);
int choice_page_input(choice_page *p, int input);
/* The mouse, in the pixels of a window of win_w x win_h: over a card it focuses it, a click chooses it
   (or goes back, on the close button), the wheel scrolls (steps, up > 0). Returns as choice_page_input. */
int choice_page_mouse(choice_page *p, int win_w, int win_h, float x, float y, bool moved, bool clicked, float wheel);

/* The page as layers over a window of win_w x win_h, as the overlay's: a dim over the whole window,
   then the panel at x, y, w, h, which choice_page_draw draws on a transparent canvas of that size. */
void choice_page_layer(const choice_page *p, int win_w, int win_h, ov_layer *l);
void choice_page_draw(choice_page *p, canvas *c, int win_w, int win_h);

#endif
