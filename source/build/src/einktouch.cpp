// Touch controls for e-ink readers.
//
// The touch panel and the reader's few buttons are read straight from the Linux input
// devices. There are two modes. While playing, the bottom left of the screen is a
// movement pad, the bottom right holds the action buttons, and a row of small buttons
// runs along the top; a drag anywhere else turns the view. Everywhere else (menus, title
// and score screens) a tap is a mouse click where the finger is. The top left corner is
// always the Escape key, which opens the menu and goes back in it.

#include "eink.h"

#ifdef EDUKE32_EINK

#include "baselayer.h"
#include "sdl_inc.h"
#include "timer.h"

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

// The kernel headers of the oldest toolchain predate multitouch slots.
enum
{
    EINK_SYN_REPORT = 0,
    EINK_SYN_MT_REPORT = 2,

    EINK_ABS_X = 0x00,
    EINK_ABS_Y = 0x01,
    EINK_ABS_PRESSURE = 0x18,
    EINK_ABS_MT_SLOT = 0x2f,
    EINK_ABS_MT_TOUCH_MAJOR = 0x30,
    EINK_ABS_MT_POSITION_X = 0x35,
    EINK_ABS_MT_POSITION_Y = 0x36,
    EINK_ABS_MT_TRACKING_ID = 0x39,

    EINK_BTN_TOUCH = 0x14a,
    EINK_KEY_H = 35,
    EINK_KEY_F1 = 59,
    EINK_KEY_HOME = 102,
    EINK_KEY_POWER = 116,
    EINK_KEY_PAGE_BACK = 193,
    EINK_KEY_PAGE_FORWARD = 194,
};

enum
{
    MAXDEVICES = 8,
    MAXCONTACTS = 5,
    MAXBUTTONS = 16,
    MAXQUEUED = 64,
};

// What a finger on the glass is doing.
enum
{
    OWNER_NONE = -1,     // nothing yet, or nothing at all
    OWNER_POINTER = -2,  // the mouse, in pointer mode
    OWNER_PAD = -3,
    OWNER_DRAG = -4,     // turning the view
    // 0 and up: the index of a control
};

struct contact_t
{
    bool down;      // as the panel last reported it
    bool touching;  // as the controls last saw it
    bool seen;      // mentioned in the report being read
    bool lifted;
    bool moved;
    int id;         // the tracking ID, on panels without slots
    vec2_t raw;
    vec2_t pos;     // on the canvas
    int owner;
};

struct device_t
{
    int fd;
    bool touch;
    bool multitouch;   // has the multitouch axes; the single-touch ones are then ignored
    bool usesSlots;
    bool sawPosition;  // in the report being read
    bool allLifted;
    int current;       // the contact that following events belong to
    vec2_t max;        // the largest raw coordinates
    contact_t contacts[MAXCONTACTS];
};

// A control on the screen: a round action button, or a small labelled box at the top.
struct control_t
{
    char label[8];
    int gamefunc;      // while held, or -1
    int scancode;      // an SDL key to press instead, or 0
    bool round;
    vec2_t center;
    vec2_t half;       // half its size; for round ones both are the radius
    int holders;       // fingers on it
};

static device_t devices[MAXDEVICES];
static int numdevices;

static int (*mode_callback)(void);
static einkbutton_t game_buttons[MAXBUTTONS];
static int num_game_buttons;

static int touch_mode = -1;
static control_t controls[MAXBUTTONS + 4];
static int numcontrols;

static struct
{
    vec2_t center;  // of the ring that is drawn
    int radius;
    int reach;      // how far from the centre a finger still takes hold of the ring
    vec2_t zone;    // a finger that lands left of and below this is on the pad too
    int holders;
    vec2_t origin;  // where the pad is at rest for the finger on it
    vec2_t at;      // the finger, relative to that
} pad;

static uint64_t functions_held, functions_sticky;
static int32_t drag_turn;
static bool quit_requested;

// The SDL events on their way out, in order. The game looks at keys and the mouse once
// per frame, so a quick tap that goes down and up within one frame would pass unseen:
// a release waits here until two frames have been shown since the last press went out.
static SDL_Event queued[MAXQUEUED];
static bool queued_release[MAXQUEUED];
static int numqueued;
static uint32_t press_frame, press_time;

// The controls as runs of pixels, rebuilt when the mode changes.
struct span_t
{
    uint16_t y, x0, x1;
    uint8_t value;
};

static span_t *spans;
static int numspans, maxspans;
static uint32_t draw_serial;
static vec2_t spans_canvas;

extern char textfont[2048];


//
// Setup
//

void einkTouchSetup(int (*modeCallback)(void), einkbutton_t const *buttons, int32_t numButtons)
{
    mode_callback    = modeCallback;
    num_game_buttons = min<int>(numButtons, MAXBUTTONS);

    for (int i = 0; i < num_game_buttons; ++i)
        game_buttons[i] = buttons[i];

    touch_mode = -1;
}

static bool test_bit(uint8_t const *bits, int const bit) { return (bits[bit >> 3] >> (bit & 7)) & 1; }

void einkTouchInit(void)
{
    if (numdevices)
        return;

    for (int i = 0; i < 32 && numdevices < MAXDEVICES; ++i)
    {
        char path[32];
        Bsnprintf(path, sizeof(path), "/dev/input/event%d", i);

        int const fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0)
            continue;

        auto const maximum = [fd](int axis)
        {
            struct input_absinfo info = {};
            return ioctl(fd, EVIOCGABS(axis), &info) < 0 ? 0 : info.maximum;
        };

        device_t &device = devices[numdevices++];
        device           = {};
        device.fd        = fd;
        device.max       = { maximum(EINK_ABS_MT_POSITION_X), maximum(EINK_ABS_MT_POSITION_Y) };
        device.touch      = device.max.x > 0 && device.max.y > 0;
        device.multitouch = device.touch;

        if (!device.touch)
        {
            // An older panel that follows one finger only. Other devices with axes
            // are motion sensors, which have no touch key.
            uint8_t keys[(KEY_MAX + 8) / 8] = {};

            if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0 && test_bit(keys, EINK_BTN_TOUCH))
            {
                device.max   = { maximum(EINK_ABS_X), maximum(EINK_ABS_Y) };
                device.touch = device.max.x > 0 && device.max.y > 0;
            }
        }

        for (auto &contact : device.contacts)
            contact.owner = OWNER_NONE;

        // A Kindle's own software keeps running, and must not see what is meant for
        // the game.
        if (einkIsKindle())
            ioctl(fd, EVIOCGRAB, 1);

        char name[64] = "?";
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);

        if (g_einkLog || device.touch)
            LOG_F(INFO, "E-ink: input %s \"%s\"%s, range %dx%d.", path, name, device.touch ? " (touch)" : "", device.max.x, device.max.y);
    }
}

void einkTouchUninit(void)
{
    for (int i = 0; i < numdevices; ++i)
        close(devices[i].fd);

    numdevices = 0;
    DO_FREE_AND_NULL(spans);
    numspans = maxspans = 0;
}

void einkTouchWait(int32_t const milliseconds)
{
    struct pollfd fds[MAXDEVICES];
    struct input_event events[32];

    for (int i = 0; i < numdevices; ++i)
        fds[i] = { devices[i].fd, POLLIN, 0 };

    // What was touched before the wait began does not count, and neither does a finger
    // that is only just leaving.
    usleep(500 * 1000);

    for (int i = 0; i < numdevices; ++i)
        while (read(devices[i].fd, events, sizeof(events)) > 0) { }

    int remaining = milliseconds;

    while (numdevices && remaining > 0)
    {
        int const step = min(remaining, 250);
        remaining -= step;

        if (poll(fds, numdevices, step) <= 0)
            continue;

        for (int i = 0; i < numdevices; ++i)
        {
            ssize_t len;

            while ((len = read(devices[i].fd, events, sizeof(events))) > 0)
            {
                for (size_t e = 0; e < len / sizeof(events[0]); ++e)
                {
                    auto const &event = events[e];

                    if ((event.type == EV_KEY && event.value == 1) || (event.type == EV_ABS && devices[i].touch))
                        return;
                }
            }
        }
    }

    if (!numdevices)
        usleep(min(milliseconds, 10000) * 1000);
}


//
// Layout and drawing
//

static void add_span(int const y, int x0, int x1, uint8_t const value)
{
    if (y < 0 || y >= spans_canvas.y)
        return;

    x0 = max(x0, 0);
    x1 = min(x1, spans_canvas.x);

    if (x0 >= x1)
        return;

    if (numspans == maxspans)
    {
        maxspans = maxspans ? maxspans << 1 : 4096;
        spans    = (span_t *)Xrealloc(spans, maxspans * sizeof(span_t));
    }

    spans[numspans++] = { (uint16_t)y, (uint16_t)x0, (uint16_t)x1, value };
}

// A ring between two radii.
static void add_ring(vec2_t const center, int const inner, int const outer, uint8_t const value)
{
    for (int dy = -outer; dy <= outer; ++dy)
    {
        int const wide = (int)sqrtf((float)(outer * outer - dy * dy));

        if (klabs(dy) >= inner)
            add_span(center.y + dy, center.x - wide, center.x + wide + 1, value);
        else
        {
            int const narrow = (int)sqrtf((float)(inner * inner - dy * dy));
            add_span(center.y + dy, center.x - wide, center.x - narrow + 1, value);
            add_span(center.y + dy, center.x + narrow, center.x + wide + 1, value);
        }
    }
}

static void add_box(vec2_t const center, vec2_t const half, uint8_t const value)
{
    for (int y = center.y - half.y; y < center.y + half.y; ++y)
        add_span(y, center.x - half.x, center.x + half.x, value);
}

// The outline of a box, `thick` pixels inwards from its edge.
static void add_frame(vec2_t const center, vec2_t const half, int const thick, uint8_t const value)
{
    for (int y = center.y - half.y; y < center.y + half.y; ++y)
    {
        if (y < center.y - half.y + thick || y >= center.y + half.y - thick)
            add_span(y, center.x - half.x, center.x + half.x, value);
        else
        {
            add_span(y, center.x - half.x, center.x - half.x + thick, value);
            add_span(y, center.x + half.x - thick, center.x + half.x, value);
        }
    }
}

// Text in the engine's 8x8 font, each dot `scale` pixels, grown by `grow` on all sides.
static void add_text(vec2_t const center, char const *text, int const scale, int const grow, uint8_t const value)
{
    int const len  = (int)strlen(text);
    int const left = center.x - len * 8 * scale / 2;
    int const top  = center.y - 7 * scale / 2;

    for (int row = 0; row < 8; ++row)
    {
        for (int line = -grow; line < scale + grow; ++line)
        {
            for (int i = 0; i < len; ++i)
            {
                uint8_t const bits = textfont[((uint8_t)text[i] << 3) + row];

                for (int col = 0; col < 8; ++col)
                {
                    if (bits & (0x80 >> col))
                    {
                        int const x = left + (i * 8 + col) * scale;
                        add_span(top + row * scale + line, x - grow, x + scale + grow, value);
                    }
                }
            }
        }
    }
}

static control_t &add_control(char const *label, int const gamefunc, int const scancode, bool const round, vec2_t const center, vec2_t const half)
{
    control_t &control = controls[numcontrols++];
    control            = {};
    Bstrncpyz(control.label, label, sizeof(control.label));
    control.gamefunc = gamefunc;
    control.scancode = scancode;
    control.round    = round;
    control.center   = center;
    control.half     = half;
    return control;
}

static void layout(vec2_t const canvas)
{
    // Sizes follow the screen's height, which is about 9 cm on a 6" reader.
    int const unit   = canvas.y / 100;
    int const margin = unit * 3;

    numcontrols  = 0;
    numspans     = 0;
    spans_canvas = canvas;
    pad          = {};

    vec2_t const boxHalf = { unit * 9, unit * 5 };
    int const    boxStep = boxHalf.x * 2 + unit * 2;

    add_control(touch_mode == EINK_TOUCH_GAME ? "MENU" : "BACK", -1, SDL_SCANCODE_ESCAPE, false,
                { margin + boxHalf.x, margin + boxHalf.y }, boxHalf);

    if (touch_mode == EINK_TOUCH_GAME)
    {
        pad.radius = unit * 17;
        pad.reach  = pad.radius * 3 / 2;
        // The game shows health and ammunition along the bottom edge.
        int const bottom = canvas.y - unit * 12;

        pad.center = { margin + pad.radius + unit * 2, bottom - pad.radius - unit * 2 };
        // The left of the screen below the row of buttons. Nothing else is there, and a
        // thumb that misses the ring should not do something else instead.
        pad.zone = { canvas.x * 9 / 20, margin + boxHalf.y * 2 + unit * 2 };

        int const radius = unit * 10;
        int const step   = radius * 2 + unit * 3;
        int       round = 0, box = 0;

        for (int i = 0; i < num_game_buttons; ++i)
        {
            auto const &button = game_buttons[i];

            if (button.place == EINK_PLACE_BOTTOM_RIGHT)
            {
                // two columns, filled from the corner outwards
                vec2_t const center = { canvas.x - margin - radius - (round & 1) * step,
                                        bottom - radius - (round >> 1) * step };
                add_control(button.label, button.gamefunc, 0, true, center, { radius, radius });
                ++round;
            }
            else if (button.place == EINK_PLACE_TOP_RIGHT)
            {
                vec2_t const center = { canvas.x - margin - boxHalf.x - box * boxStep, margin + boxHalf.y };
                add_control(button.label, button.gamefunc, 0, false, center, boxHalf);
                ++box;
            }
        }
    }
    else
    {
        add_control("OK", -1, SDL_SCANCODE_RETURN, false, { canvas.x - margin - boxHalf.x, margin + boxHalf.y }, boxHalf);
    }

    // Everything is drawn as a black line with a white edge, so that it shows on any
    // picture and leaves the picture visible.
    int const line = max(2, unit / 3);
    int const edge = max(2, unit / 4);
    int const dot  = max(2, unit / 2);  // one dot of the label font

    if (pad.radius)
    {
        add_ring(pad.center, pad.radius - line - edge, pad.radius + edge, 255);
        add_ring(pad.center, pad.radius - line, pad.radius, 0);

        // a mark in the middle, where the pad is at rest
        add_ring(pad.center, 0, unit * 2 + edge, 255);
        add_ring(pad.center, 0, unit * 2, 0);
    }

    for (int i = 0; i < numcontrols; ++i)
    {
        auto const &control = controls[i];

        if (control.round)
        {
            add_ring(control.center, control.half.x - line - edge, control.half.x + edge, 255);
            add_ring(control.center, control.half.x - line, control.half.x, 0);
        }
        else
        {
            add_box(control.center, { control.half.x + edge, control.half.y + edge }, 255);
            add_frame(control.center, control.half, line, 0);
        }

        if (control.round)
            add_text(control.center, control.label, dot, edge, 255);
        add_text(control.center, control.label, dot, 0, 0);
    }

    ++draw_serial;
}

void einkTouchDraw(uint8_t *canvas, int32_t const width, int32_t const height)
{
    if (touch_mode < 0)
        return;

    if (spans_canvas.x != width || spans_canvas.y != height)
        layout({ width, height });

    for (int i = 0; i < numspans; ++i)
    {
        auto const &span = spans[i];
        memset(canvas + (size_t)span.y * width + span.x0, span.value, span.x1 - span.x0);
    }
}

uint32_t einkTouchDrawSerial(void) { return draw_serial; }


//
// Events for the rest of the engine
//

static void flush_events(void)
{
    int sent = 0;

    for (; sent < numqueued; ++sent)
    {
        if (queued_release[sent])
        {
            // two frames: the press may have arrived after the game looked at its input
            // for the first of them. The time limit is for screens that are not redrawn.
            if (einkGetFrameCount() - press_frame < 2 && timerGetTicks() - press_time < 500)
                break;
        }
        else if (queued[sent].type == SDL_KEYDOWN || queued[sent].type == SDL_MOUSEBUTTONDOWN)
        {
            press_frame = einkGetFrameCount();
            press_time  = timerGetTicks();
        }

        SDL_PushEvent(&queued[sent]);
    }

    if (sent)
    {
        numqueued -= sent;
        memmove(queued, queued + sent, numqueued * sizeof(queued[0]));
        memmove(queued_release, queued_release + sent, numqueued * sizeof(queued_release[0]));
    }
}

static void push_event(SDL_Event const &event, bool const release)
{
    if (numqueued == MAXQUEUED)
    {
        // Only pointer movement may be lost: a press without its release would stick.
        if (event.type == SDL_MOUSEMOTION)
            return;

        for (int i = 0; i < numqueued; ++i)
            if (queued[i].type == SDL_MOUSEMOTION)
            {
                --numqueued;
                memmove(queued + i, queued + i + 1, (numqueued - i) * sizeof(queued[0]));
                memmove(queued_release + i, queued_release + i + 1, (numqueued - i) * sizeof(queued_release[0]));
                break;
            }

        if (numqueued == MAXQUEUED)
            return;
    }

    queued[numqueued]         = event;
    queued_release[numqueued] = release;
    ++numqueued;
}

static void send_key(int const scancode, bool const down)
{
    SDL_Event event           = {};
    event.type                = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.state           = down ? SDL_PRESSED : SDL_RELEASED;
    event.key.keysym.scancode = (SDL_Scancode)scancode;
    event.key.keysym.sym      = SDL_GetKeyFromScancode((SDL_Scancode)scancode);

    push_event(event, !down);
}

static void send_pointer(vec2_t const canvas, int const button)  // button: 1 down, 0 up, -1 neither
{
    vec2_t window;
    einkCanvasToWindow(canvas, { xres, yres }, &window);

    SDL_Event event = {};

    if (button != 0)
    {
        event.type     = SDL_MOUSEMOTION;
        event.motion.x = window.x;
        event.motion.y = window.y;
        push_event(event, false);
    }

    if (button >= 0)
    {
        event               = {};
        event.type          = button ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        event.button.button = SDL_BUTTON_LEFT;
        event.button.state  = button ? SDL_PRESSED : SDL_RELEASED;
        event.button.x      = window.x;
        event.button.y      = window.y;

        push_event(event, !button);
    }
}

static void hold_control(control_t &control, bool const hold)
{
    control.holders += hold ? 1 : -1;

    if (hold ? control.holders != 1 : control.holders != 0)
        return;

    if (control.scancode)
        send_key(control.scancode, hold);
    else if (control.gamefunc >= 0 && control.gamefunc < 64)
    {
        if (hold)
        {
            functions_held   |= UINT64_C(1) << control.gamefunc;
            functions_sticky |= UINT64_C(1) << control.gamefunc;
        }
        else
            functions_held &= ~(UINT64_C(1) << control.gamefunc);
    }
}


//
// What fingers do
//

static int control_at(vec2_t const pos)
{
    for (int i = 0; i < numcontrols; ++i)
    {
        auto const &control = controls[i];
        int const   dx = pos.x - control.center.x, dy = pos.y - control.center.y;

        // a little slack around each, for thumbs
        if (control.round ? dx * dx + dy * dy <= control.half.x * control.half.x * 3 / 2
                          : klabs(dx) <= control.half.x * 5 / 4 && klabs(dy) <= control.half.y * 5 / 4)
            return i;
    }

    return OWNER_NONE;
}

static void finger_down(contact_t &contact)
{
    contact.owner = control_at(contact.pos);

    if (contact.owner >= 0)
    {
        hold_control(controls[contact.owner], true);
        return;
    }

    if (touch_mode != EINK_TOUCH_GAME)
    {
        // one mouse only: the first finger
        for (int d = 0; d < numdevices; ++d)
            for (auto const &other : devices[d].contacts)
                if (&other != &contact && other.owner == OWNER_POINTER)
                    return;

        contact.owner = OWNER_POINTER;
        send_pointer(contact.pos, 1);
        return;
    }

    if (pad.radius && contact.pos.x < pad.zone.x && contact.pos.y > pad.zone.y)
    {
        // A second thumb on the pad's side does nothing, rather than turn the view.
        if (pad.holders)
            return;

        int const dx = contact.pos.x - pad.center.x, dy = contact.pos.y - pad.center.y;

        // On the ring or close to it, the pad is the ring: where the finger lands says
        // which way to go. Anywhere else the pad is where the finger landed, at rest,
        // and moving the finger from there says it.
        pad.origin    = dx * dx + dy * dy <= pad.reach * pad.reach ? pad.center : contact.pos;
        contact.owner = OWNER_PAD;
        pad.holders   = 1;
        pad.at        = { contact.pos.x - pad.origin.x, contact.pos.y - pad.origin.y };
        return;
    }

    contact.owner = OWNER_DRAG;
}

static void finger_move(contact_t &contact, vec2_t const from)
{
    switch (contact.owner)
    {
        case OWNER_POINTER: send_pointer(contact.pos, -1); break;
        case OWNER_PAD: pad.at = { contact.pos.x - pad.origin.x, contact.pos.y - pad.origin.y }; break;
        case OWNER_DRAG: drag_turn += contact.pos.x - from.x; break;
    }
}

static void finger_up(contact_t &contact)
{
    if (contact.owner >= 0)
        hold_control(controls[contact.owner], false);
    else if (contact.owner == OWNER_POINTER)
        send_pointer(contact.pos, 0);
    else if (contact.owner == OWNER_PAD)
    {
        pad.holders = 0;
        pad.at      = {};
    }

    contact.owner = OWNER_NONE;
}

static void release_everything(void)
{
    for (int d = 0; d < numdevices; ++d)
        for (auto &contact : devices[d].contacts)
            if (contact.touching)
            {
                finger_up(contact);
                // The finger is still down; it takes hold of nothing until it lifts.
                contact.owner = OWNER_NONE;
            }

    functions_held = 0;
    drag_turn      = 0;
    pad.holders    = 0;
    pad.at         = {};
}

static vec2_t raw_to_canvas(device_t const &device, vec2_t raw)
{
    auto const   layout = einkGetTouchLayout();
    vec2_t const canvas = einkGetCanvasSize();
    vec2_t       maxv   = device.max;

    if (layout.swapAxes)
    {
        raw  = { raw.y, raw.x };
        maxv = { maxv.y, maxv.x };
    }

    if (maxv.x <= 0)
        maxv.x = canvas.x - 1;
    if (maxv.y <= 0)
        maxv.y = canvas.y - 1;

    if (layout.mirrorX)
        raw.x = maxv.x - raw.x;
    if (layout.mirrorY)
        raw.y = maxv.y - raw.y;

    // Some panels report a finer grid than the screen has pixels.
    return { clamp((int)((int64_t)raw.x * (canvas.x - 1) / maxv.x), 0, canvas.x - 1),
             clamp((int)((int64_t)raw.y * (canvas.y - 1) / maxv.y), 0, canvas.y - 1) };
}

// Acts on what a report said about each finger.
static void end_report(device_t &device)
{
    for (auto &contact : device.contacts)
    {
        // Panels without slots do not say when one finger of several lifts: it just
        // stops being listed. Lifting the last is BTN_TOUCH 0, or a touch size of 0.
        if (!device.usesSlots && contact.down && (device.allLifted || (device.sawPosition && !contact.seen)))
            contact.lifted = true;

        if (contact.lifted)
        {
            contact.down = false;

            if (contact.touching)
            {
                contact.touching = false;
                finger_up(contact);
            }
        }
        else if (contact.down && contact.moved)
        {
            vec2_t const from = contact.pos;
            contact.pos       = raw_to_canvas(device, contact.raw);

            if (!contact.touching)
            {
                contact.touching = true;
                finger_down(contact);
            }
            else
                finger_move(contact, from);
        }

        contact.seen = contact.lifted = contact.moved = false;
    }

    device.sawPosition = device.allLifted = false;

    if (!device.usesSlots)
        device.current = 0;
}

static contact_t &current_contact(device_t &device) { return device.contacts[clamp(device.current, 0, MAXCONTACTS - 1)]; }

static void hardware_key(int const code, bool const down)
{
    switch (code)
    {
        case EINK_KEY_POWER:
        case EINK_KEY_F1:  // the sleep cover
        case EINK_KEY_H:   // the same, on the Elipsa
            if (down)
                quit_requested = true;
            break;

        case EINK_KEY_HOME: send_key(SDL_SCANCODE_ESCAPE, down); break;

        case EINK_KEY_PAGE_BACK:
        case EINK_KEY_PAGE_FORWARD:
        {
            if (touch_mode != EINK_TOUCH_GAME)
            {
                send_key(code == EINK_KEY_PAGE_BACK ? SDL_SCANCODE_UP : SDL_SCANCODE_DOWN, down);
                break;
            }

            int const place = code == EINK_KEY_PAGE_BACK ? EINK_PLACE_KEY_PAGE_BACK : EINK_PLACE_KEY_PAGE_FORWARD;

            for (int i = 0; i < num_game_buttons; ++i)
            {
                int const gamefunc = game_buttons[i].gamefunc;

                if (game_buttons[i].place != place || gamefunc < 0 || gamefunc >= 64)
                    continue;

                if (down)
                {
                    functions_held   |= UINT64_C(1) << gamefunc;
                    functions_sticky |= UINT64_C(1) << gamefunc;
                }
                else
                    functions_held &= ~(UINT64_C(1) << gamefunc);
            }
            break;
        }
    }
}

static void feed(device_t &device, struct input_event const &event)
{
    if (g_einkLog && !(event.type == EV_ABS && !device.touch))
        LOG_F(INFO, "E-ink: input %d: %d %#x %d", (int)(&device - devices), event.type, event.code, event.value);

    switch (event.type)
    {
        case EV_ABS:
            if (!device.touch)
                break;

            switch (event.code)
            {
                case EINK_ABS_MT_SLOT:
                    device.usesSlots = true;
                    device.current   = event.value;
                    break;

                case EINK_ABS_MT_TRACKING_ID:
                    if (event.value < 0)
                        current_contact(device).lifted = true;
                    else if (device.usesSlots)
                    {
                        auto &contact = current_contact(device);
                        contact.down  = true;
                        contact.id    = event.value;
                    }
                    else
                    {
                        // The tracking ID stands in for the slot: find the finger that
                        // has it, or a free place for a new one.
                        int found = -1, spare = -1;

                        for (int i = 0; i < MAXCONTACTS; ++i)
                        {
                            if (device.contacts[i].down && device.contacts[i].id == event.value)
                                found = i;
                            else if (!device.contacts[i].down && !device.contacts[i].seen && spare < 0)
                                spare = i;
                        }

                        device.current = found >= 0 ? found : max(spare, 0);

                        auto &contact = current_contact(device);
                        contact.id    = event.value;
                        contact.seen  = true;
                    }
                    break;

                case EINK_ABS_X:
                case EINK_ABS_Y:
                    // Multitouch panels repeat their first finger here.
                    if (device.multitouch)
                        break;
                    fallthrough__;
                case EINK_ABS_MT_POSITION_X:
                case EINK_ABS_MT_POSITION_Y:
                {
                    auto &contact = current_contact(device);

                    if (event.code == EINK_ABS_MT_POSITION_X || event.code == EINK_ABS_X)
                        contact.raw.x = event.value;
                    else
                        contact.raw.y = event.value;

                    contact.down = contact.seen = contact.moved = true;
                    device.sawPosition                          = true;
                    break;
                }

                case EINK_ABS_PRESSURE:
                    if (device.multitouch)
                        break;
                    fallthrough__;
                case EINK_ABS_MT_TOUCH_MAJOR:
                    if (event.value == 0 && !device.usesSlots)
                        current_contact(device).lifted = true;
                    break;
            }
            break;

        case EV_KEY:
            if (event.code == EINK_BTN_TOUCH)
            {
                if (event.value == 0)
                    device.allLifted = true;
            }
            else if (event.value < 2)  // 2 is key repeat
                hardware_key(event.code, event.value == 1);
            break;

        case EV_SYN:
            if (event.code == EINK_SYN_REPORT)
                end_report(device);
            else if (event.code == EINK_SYN_MT_REPORT && !device.usesSlots)
                ++device.current;
            break;
    }
}

bool einkTouchPoll(void)
{
    int const mode = mode_callback ? mode_callback() : EINK_TOUCH_POINTER;

    if (mode != touch_mode)
    {
        release_everything();

        // Leaving play for a menu is a good moment to clear the ghosts that fast
        // updates leave on the panel.
        if (touch_mode == EINK_TOUCH_GAME)
            einkRequestFullRefresh();

        einkSetReading(mode != EINK_TOUCH_GAME);

        touch_mode     = mode;
        spans_canvas.x = 0;  // lay the controls out anew
        ++draw_serial;
    }

    for (int d = 0; d < numdevices; ++d)
    {
        struct input_event events[32];
        ssize_t len;

        while ((len = read(devices[d].fd, events, sizeof(events))) > 0)
        {
            for (size_t i = 0; i < len / sizeof(events[0]); ++i)
                feed(devices[d], events[i]);
        }
    }

    flush_events();

    return quit_requested;
}

bool einkTouchQuitRequested(void) { return quit_requested; }

uint64_t einkTouchGetFunctions(void)
{
    uint64_t const functions = functions_held | functions_sticky;
    functions_sticky         = 0;
    return functions;
}

void einkTouchGetAnalog(int32_t *move, int32_t *turn, int32_t *drag)
{
    *move = *turn = 0;

    if (pad.holders && pad.radius)
    {
        // A thumb does not push straight up or straight sideways, and on a paper screen
        // the view lags too far behind to correct by eye. So an axis counts in full
        // only from the diagonal on, and not at all within some 24 degrees of the other
        // axis: forward is forward, without a turn in it.
        auto const gated = [](int value, int other) -> int
        {
            int const a = klabs(value), b = klabs(other);

            if (a >= b)
                return value;

            // 115/256 is the tangent of those 24 degrees
            return (int)((int64_t)value * clamp((a * 256 - b * 115) * 256 / (b * 141), 0, 256) / 256);
        };

        // nothing happens in the middle fifth, and `full` from it is full speed
        auto const axis = [](int value, int full) -> int32_t
        {
            int const dead  = pad.radius / 5;
            int const range = full - dead;
            int const size  = clamp(klabs(value) - dead, 0, range);
            return ksgn(value) * (size * 32767 / range);
        };

        // Walking is at full speed well before the rim: there is little use for a
        // slow walk, and a thumb should not have to find the rim for a fast one.
        *move = -axis(gated(pad.at.y, pad.at.x), pad.radius * 7 / 10);

        // Turning at the speed of a joystick would spin the view a quarter turn between
        // two frames of a paper screen. At the rim it gets a quarter turn a second, and
        // near the middle much less, for aiming.
        int32_t const side = axis(gated(pad.at.x, pad.at.y), pad.radius);
        *turn = (int32_t)((int64_t)side * klabs(side) / 32767) * 3 / 10;

    }

    if (g_einkLog)
    {
        static int32_t last_move, last_turn;

        if (*move != last_move || *turn != last_turn)
            LOG_F(INFO, "E-ink: pad at %d,%d: move %d, turn %d.", pad.at.x, pad.at.y, *move, *turn);

        last_move = *move;
        last_turn = *turn;
    }

    // a drag across the whole screen is a third of a turn
    vec2_t const canvas = einkGetCanvasSize();
    *drag     = canvas.x ? drag_turn * 21845 / canvas.x : 0;
    drag_turn = 0;
}

#endif  // EDUKE32_EINK
