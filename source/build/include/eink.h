// E-ink readers: the screen (einkpanel.cpp) and the touch controls (einktouch.cpp).
//
// SDL runs with its dummy video driver on these devices. The 8-bit frame the software
// renderer produces is turned to black and white here and handed to the kernel's e-ink
// driver, and the touch panel is read straight from the Linux input devices.

#ifndef eink_h_
#define eink_h_

#ifdef EDUKE32_EINK

#include "compat.h"

//
// The screen
//

// Opens the reader's screen. Returns false, with the reason logged, when there is none
// that can be driven.
bool einkInit(void);
void einkUninit(void);

// The screen as the game sees it: turned to be wider than tall.
vec2_t einkGetCanvasSize(void);

// How many screen pixels wide and tall a game pixel should be by default: the fewest
// that leave a reader's processor a picture it can draw a few times a second.
int32_t einkGetDefaultScale(void);

// Takes the palette the following frames are drawn in, as 256 r/g/b/x entries.
void einkSetPalette(uint8_t const *palette);

// Shows an 8-bit frame of width*height pixels. The panel takes a few pictures a second
// at best, and only the parts of the screen it is done with can be sent anew: the rest
// of the frame waits, and is dropped when a later frame gets there first. This paces
// the game to some twenty frames a second, so that it draws few frames nobody sees and
// still reads the controls often.
void einkPresent(uint8_t const *frame, int32_t width, int32_t height);

// Whether the frames that follow are for reading, such as menus, rather than play. They
// are then drawn with more contrast and less gray.
void einkSetReading(bool on);

// Asks for the next frame to be shown with a flash that clears ghosting.
void einkRequestFullRefresh(void);

// How many frames einkPresent() has been given.
uint32_t einkGetFrameCount(void);

// Fills the screen with a message and waits for a tap, or a minute. Works before
// einkInit() too.
void einkMessage(char const *title, char const *text);

// Where a point on the canvas lies in the frame last given to einkPresent(), scaled to a
// window of the given size. Returns false when the point is outside the picture.
bool einkCanvasToWindow(vec2_t canvas, vec2_t window, vec2_t *result);

// How the touch panel's axes relate to the canvas.
typedef struct
{
    bool swapAxes;
    bool mirrorX, mirrorY;  // applied after swapping
} einktouchlayout_t;

einktouchlayout_t einkGetTouchLayout(void);

// Whether the reader is a Kindle, whose own software keeps running beside the game.
bool einkIsKindle(void);

// Set when EDUKE32_EINK_LOG is in the environment: the input devices, their events and
// the screen updates are logged.
extern bool g_einkLog;


//
// Touch controls
//

enum einktouchmode_t
{
    EINK_TOUCH_POINTER,  // menus and everything else that is not play: a tap is a click
    EINK_TOUCH_GAME,     // the movement pad and the buttons
};

// Where a button sits. Buttons stack away from their corner in the order given.
enum einkbuttonplace_t
{
    EINK_PLACE_BOTTOM_RIGHT,      // the large action buttons
    EINK_PLACE_TOP_RIGHT,         // a row of small buttons
    EINK_PLACE_KEY_PAGE_BACK,     // not on the screen: the reader's page-turn buttons,
    EINK_PLACE_KEY_PAGE_FORWARD,  // on the models that have them
};

typedef struct
{
    char const *label;      // a few capitals or digits
    int16_t gamefunc;       // the game function held while the button is
    uint8_t place;          // einkbuttonplace_t
} einkbutton_t;

// The game describes its controls once at startup. modeCallback is asked on every poll
// which of the two modes applies.
void einkTouchSetup(int (*modeCallback)(void), einkbutton_t const *buttons, int32_t numButtons);

void einkTouchInit(void);
void einkTouchUninit(void);

// Waits until the screen is touched or a button pressed, or for the given time.
void einkTouchWait(int32_t milliseconds);

// Reads the input devices. In pointer mode taps become SDL mouse events; the corner
// buttons become SDL key events in either mode. Returns true when the reader's power
// button or sleep cover asked to quit.
bool einkTouchPoll(void);

// Whether the power button or sleep cover has asked to quit since the game started.
// The game's main loop looks at this and shuts down properly.
bool einkTouchQuitRequested(void);

// The state of the game controls, for the control library: a bit per game function held,
// the pad's position from -32767 to 32767 (forward and right are positive), and how far
// a finger dragged across the picture since the last call, in mouse units.
uint64_t einkTouchGetFunctions(void);
void einkTouchGetAnalog(int32_t *move, int32_t *turn, int32_t *drag);

// Draws the controls over a canvas of 8-bit gray pixels. Called by the panel code.
void einkTouchDraw(uint8_t *canvas, int32_t width, int32_t height);

// Changes whenever the controls would be drawn differently.
uint32_t einkTouchDrawSerial(void);

#endif  // EDUKE32_EINK

#endif  // eink_h_
