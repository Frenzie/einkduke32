// The e-ink screen: the Linux framebuffer, mapped into memory, and the driver call that
// makes the panel show what was drawn there.
//
// Kobo kernels have two such drivers in current readers: mxc_epdc_fb on i.MX boards
// (Mk.7 and later: Clara HD, Libra, Libra 2, Clara 2E, ...) and hwtcon on MediaTek boards
// (Clara BW/Colour, Libra Colour, Elipsa 2E). Kindles name theirs the same and take
// update calls of their own, which differ between generations. Drawing happens in
// whatever depth and rotation the reader's own software left behind, so there is no mode
// to restore.
//
// The game's frame is scaled up by a whole number and turned to pure black and white with
// a dither, because the fast two-level waveform is the only one quick enough for moving
// pictures. Even that one takes the panel about a quarter of a second, and a pixel that
// is on its way cannot be sent elsewhere: an update that touches it is held back by the
// driver until it has arrived. So the screen is kept track of in tiles. A tile is sent
// when it has changed and the panel is done with what it was sent before, with whatever
// the game shows by then; tiles that did not change are left alone and cost nothing.
// Where the picture has stood still for a moment it can be sent again in real grays,
// which the panel can show but not quickly. That is off unless asked for: on a Kobo
// Libra 2 it looked much worse than the black-and-white picture it replaced.

#include "eink.h"

#ifdef EDUKE32_EINK

#include "baselayer.h"
#include "timer.h"

#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <atomic>

bool g_einkLog;

enum
{
    MXCFB_SEND_UPDATE_V2 = 0x4048462e,
    // the update call without the size of its struct, which goes in bits 16 and up
    SEND_UPDATE = 0x4000462e,
    HWTCON_SEND_UPDATE = 0x4024462e,
    HWTCON_WAIT_FOR_UPDATE_SUBMISSION = 0x40044637,
    // Blocks until the update with the given marker is on the glass. Kobo's two drivers
    // share the number and the struct: the marker and a word the kernel writes.
    WAIT_FOR_UPDATE_COMPLETE = 0xc008462f,

    UPDATE_MODE_PARTIAL = 0,
    UPDATE_MODE_FULL = 1,

    WAVEFORM_DU = 1,
    WAVEFORM_GC16 = 2,
    WAVEFORM_GC16_FAST = 3,
    MXCFB_WAVEFORM_GC4 = 3,
    MXCFB_WAVEFORM_A2 = 4,
    MXCFB_WAVEFORM_GL16 = 5,
    MXCFB_WAVEFORM_DU4 = 8,  // Mark 9 boards
    HWTCON_WAVEFORM_GL16 = 3,
    HWTCON_WAVEFORM_A2 = 6,
    WAVEFORM_AUTO = 257,

    TEMP_USE_AMBIENT = 0x1000,
    TEMP_USE_AUTO = 0x1001,
};

struct einkrect_t
{
    uint32_t top, left, width, height;
};

// struct mxcfb_update_data, the version Kobo kernels take since the Mark 7 boards.
struct mxcfbupdate_t
{
    einkrect_t region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int32_t temp;
    uint32_t flags;
    int32_t dither_mode;
    int32_t quant_bit;
    uint32_t alt_buffer[7];
};

// struct hwtcon_update_data.
struct hwtconupdate_t
{
    einkrect_t region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    uint32_t flags;
    int32_t dither_mode;
};

// The ioctl numbers above encode these sizes.
EDUKE32_STATIC_ASSERT(sizeof(mxcfbupdate_t) == 0x48);
EDUKE32_STATIC_ASSERT(sizeof(hwtconupdate_t) == 0x24);

enum einkdriver_t
{
    DRIVER_NONE,
    DRIVER_MXCFB,
    DRIVER_HWTCON,
    DRIVER_KINDLE,
};

// The sizes of the update structs Kindle kernels have taken over the years. A kernel
// refuses the ones that are not its own, so they are tried in turn and the one that
// works is kept.
static uint8_t const kindle_sizes[] = { 0x48, 0x50, 0x58, 0x60 };

// What differs between readers and cannot be asked from the kernel: how the touch panel
// lies relative to the framebuffer's rotation. The reader's own software turns the screen
// to follow how the reader is held, and leaves it that way. The scheme is the one Plato
// uses, and agrees with FBInk's tables.
struct einkmodel_t
{
    char const *name;
    // The framebuffer rotation of portrait mode with the Kobo logo at the bottom.
    int portrait;
    // The rotation at which both touch axes are mirrored.
    int mirrorBoth;
};

static einktouchlayout_t model_layout(einkmodel_t const &model, int const rotation)
{
    auto const turned = [&](int quarters) { return (model.mirrorBoth + quarters) % 4 == rotation; };

    einktouchlayout_t layout;
    layout.swapAxes = rotation % 2 == 1;
    layout.mirrorX  = turned(0) || turned(1);
    layout.mirrorY  = turned(0) || turned(3);
    return layout;
}

// How many quarter turns clockwise the picture has to be drawn at to read upright at
// rotation `to` when the framebuffer is at rotation `from`.
static int model_turns(einkmodel_t const &model, int const from, int const to)
{
    // A spot on the glass has a position in either orientation, known from the touch
    // layout; the turn is the one that takes the second position to the first.
    enum { MAXC = 3 };

    auto const at = [&](int rotation, vec2_t spot)
    {
        auto const layout = model_layout(model, rotation);
        if (layout.swapAxes)
            spot = { spot.y, spot.x };
        if (layout.mirrorX)
            spot.x = MAXC - spot.x;
        if (layout.mirrorY)
            spot.y = MAXC - spot.y;
        return spot;
    };

    auto const turned = [](int turns, vec2_t spot) -> vec2_t
    {
        switch (turns)
        {
            case 1: return { MAXC - spot.y, spot.x };
            case 2: return { MAXC - spot.x, MAXC - spot.y };
            case 3: return { spot.y, MAXC - spot.x };
            default: return spot;
        }
    };

    static vec2_t const spots[] = { { 0, 0 }, { 1, 0 } };

    for (int turns = 0; turns < 4; ++turns)
    {
        bool match = true;
        for (auto const &spot : spots)
        {
            vec2_t const a = turned(turns, at(to, spot));
            vec2_t const b = at(from, spot);
            match &= (a.x == b.x && a.y == b.y);
        }
        if (match)
            return turns;
    }

    return 0;
}

// How the touch panel lies relative to a canvas drawn at so many quarter turns, when it
// lies as the framebuffer does. That is taken to be so on a Kindle.
static einktouchlayout_t turns_layout(int const turns)
{
    einktouchlayout_t layout;
    layout.swapAxes = turns & 1;
    layout.mirrorX  = turns == 2 || turns == 3;
    layout.mirrorY  = turns == 1 || turns == 2;
    return layout;
}

// Looks the reader up by the model number that ends the serial line in .kobo/version.
static einkmodel_t find_model(void)
{
    // Only a Kindle has this file, which holds its serial number.
    if (!access("/proc/usid", F_OK))
        return { "Kindle", 0, 0 };

    char version[256] = {};

    int const fd = open("/mnt/onboard/.kobo/version", O_RDONLY);
    if (fd >= 0)
    {
        ssize_t const len = read(fd, version, sizeof(version) - 1);
        close(fd);

        if (len > 0)
        {
            int end = len;
            while (end > 0 && (version[end - 1] == '\n' || version[end - 1] == '\r' || version[end - 1] == ' '))
                version[--end] = 0;

            if (end >= 3 && !strcmp(&version[end - 3], "388"))
                return { "Kobo Libra 2", 1, 3 };
        }
    }

    // The most common arrangement; checked on a Clara BW / Tolino Shine 5.
    return { "Kobo", 3, 2 };
}

// The kinds of update: black and white, quickly; grays, slower; and everything with a
// flash that clears what earlier pictures left behind.
enum updatekind_t
{
    UPDATE_FAST,
    UPDATE_GRAY,
    UPDATE_FULL,
    UPDATE_KINDS,
};

static struct
{
    einkdriver_t driver;
    einkmodel_t model;
    int fd;
    int powerfd;
    int kindleSize;  // index into kindle_sizes
    bool tried;      // the size is settled

    uint8_t *pixels;
    size_t mapped;
    int width, height;  // of the framebuffer
    int stride;
    int bpp;
    int rotation;

    // The quarter turns clockwise at which the canvas is drawn into the framebuffer, and
    // the framebuffer rotation the canvas reads upright at.
    int turns;
    int canvasRotation;
    vec2_t canvas;

    uint32_t marker;
    uint32_t waveform;      // for black and white
    uint32_t grayWaveform;  // for grays
    int      grayLevels;    // how many grays that one shows; 0 when grays are not used
    uint32_t grayDelay;     // how long a tile has to stand still before it gets them, in ms
    uint32_t interval;      // the least time between two pictures taken from the game, in ms

    // How long the panel takes over an update of each kind, in ms: a tile is left alone
    // for that long after it was sent. The panel is timed while it works, and these
    // follow what it is found to take.
    uint32_t busy[UPDATE_KINDS];
    bool     measure;
} panel;

// The canvas: what the panel was sent (prev) and what it should show next (cur), one byte
// per pixel, 0 or 255. canvas_gray is the picture in grays, drawn when it is called for.
static uint8_t *canvas_cur, *canvas_prev, *canvas_gray;

// Where the picture sits on the canvas, and the frame it was made from as grays at the
// game's own size.
static struct
{
    int width, height;  // of the frame
    int scale;
    vec2_t offset;
    uint8_t const *gray;
} picture;

static uint8_t *frame_gray, *frame_sharp;
static size_t   frame_alloc;

// The frame the canvas was last drawn from and the controls drawn over it then, to tell
// when the game shows the same again and there is nothing to draw.
static uint8_t *frame_last;
static uint32_t controls_last;
static uint8_t *row_wide;  // one row of the frame, stretched to the canvas

// The dither: for every screen pixel the gray above which it is white. In play the
// pattern is blue noise, which has no grid to it and scatters its dots as evenly as a
// grid would. It repeats every NOISE pixels, and is kept as rows as wide as the canvas.
// For the usual case of a game pixel no more than four screen pixels wide there is a
// table as well: for every row of the pattern, every place along it and every gray, the
// four screen pixels that gray turns into from there on.
//
// Screens to read get a table made from a small regular pattern instead. Scattered dots
// take the edges off dim lettering; a regular pattern fills a letter evenly.
enum { NOISE = 32 };
static uint8_t *noise_rows;
static uint32_t (*noise_dots)[NOISE][256];
static uint32_t (*order_dots)[NOISE][256];

static uint8_t const order_matrix[4][4] = {
    {   8, 136,  40, 168 },
    { 200,  72, 232, 104 },
    {  56, 184,  24, 152 },
    { 248, 120, 216,  88 },
};

static void make_noise(void);

static uint8_t palette_gray[256];
static bool    reading = true;

// The value the framebuffer takes for a gray.
static uint32_t fb_pixel[256];

// The screen in tiles.
enum
{
    TILE = 128,
    // The most updates sent for one picture, and the most the panel is given to work on
    // at once: its controller has a limited number of them, as few as 16.
    MAX_RECTS = 2,
    MAX_INFLIGHT = 12,
};

struct tile_t
{
    uint32_t busyUntil;  // when the panel is done with what it was sent
    uint32_t sentAt;
    bool changed;        // differs from what the panel was sent
    bool gray;           // the panel shows it in grays
    bool pick;           // to be sent now
};

static struct
{
    int cols, rows, count;
    int pending;  // tiles that have changed and are yet to be sent
    tile_t *tiles;
    uint32_t inflight[MAX_INFLIGHT];  // when each update the panel is working on ends
} grid;

// How the grays are made; see tone_measure().
static struct
{
    int  lift;       // the least the dark end is lifted in play, as a gamma in hundredths
    bool levels;     // whether every picture is stretched to use all of black to white
    int  sharpen;    // how much edges are sharpened, in hundredths
    int  lo, hi, mid;  // the grays of the frame the curve in use was made for
    bool stale;
    uint8_t lut[256];      // palette index to gray
    uint8_t toPanel[256];  // a gray to the value that looks like it as one of the panel's
} tone;

static uint32_t last_present;
static uint32_t frame_count;
static bool first_update = true;
static bool full_refresh = true;

// Milliseconds on a clock that other threads may read too.
static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000);
}

static inline bool time_before(uint32_t const a, uint32_t const b) { return (int32_t)(a - b) < 0; }

static int env_int(char const *name, int const fallback, int const lo, int const hi)
{
    char const *value = getenv(name);
    if (!value || !*value)
        return fallback;

    return clamp(Batoi(value), lo, hi);
}

bool einkInit(void)
{
    if (panel.driver != DRIVER_NONE)
        return true;

    g_einkLog = getenv("EDUKE32_EINK_LOG") != nullptr;

    int const fd = open("/dev/fb0", O_RDWR);
    if (fd < 0)
    {
        LOG_F(ERROR, "E-ink: could not open /dev/fb0: %s.", strerror(errno));
        return false;
    }

    struct fb_var_screeninfo var = {};
    struct fb_fix_screeninfo fix = {};

    if (ioctl(fd, FBIOGET_VSCREENINFO, &var) || ioctl(fd, FBIOGET_FSCREENINFO, &fix))
    {
        LOG_F(ERROR, "E-ink: could not read the framebuffer's mode: %s.", strerror(errno));
        close(fd);
        return false;
    }

    bool layoutKnown = false;
    switch (var.bits_per_pixel)
    {
        case 8: layoutKnown = true; break;
        case 16: layoutKnown = var.red.offset == 11; break;
        case 32: layoutKnown = var.red.offset == 16 || var.red.offset == 0; break;
    }

    if (!layoutKnown)
    {
        LOG_F(ERROR, "E-ink: unsupported framebuffer format: %u bits per pixel with red at bit %u.", var.bits_per_pixel, var.red.offset);
        close(fd);
        return false;
    }

    char id[sizeof(fix.id) + 1] = {};
    memcpy(id, fix.id, sizeof(fix.id));

    einkmodel_t const model = find_model();

    einkdriver_t driver = DRIVER_NONE;
    if (!strcmp(model.name, "Kindle"))
        driver = DRIVER_KINDLE;
    else if (!strcmp(id, "hwtcon"))
        driver = DRIVER_HWTCON;
    else if (!strcmp(id, "mxc_epdc_fb"))
        driver = DRIVER_MXCFB;
    else
    {
        LOG_F(ERROR, "E-ink: unsupported screen driver '%s'.", id);
        close(fd);
        return false;
    }

    size_t const mapped = fix.smem_len;
    if (mapped < (size_t)fix.line_length * var.yres)
    {
        LOG_F(ERROR, "E-ink: the framebuffer is smaller than its mode says.");
        close(fd);
        return false;
    }

    void *const pixels = mmap(nullptr, mapped, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED)
    {
        LOG_F(ERROR, "E-ink: could not map the framebuffer: %s.", strerror(errno));
        close(fd);
        return false;
    }

    panel.driver   = driver;
    panel.model    = model;
    panel.fd       = fd;
    panel.pixels   = (uint8_t *)pixels;
    panel.mapped   = mapped;
    panel.width    = var.xres;
    panel.height   = var.yres;
    panel.stride   = fix.line_length;
    panel.bpp      = var.bits_per_pixel;
    panel.rotation = var.rotate & 3;

    // The switch that powers the panel's controller up ahead of an update, on the boards
    // that have one.
    panel.powerfd = driver == DRIVER_KINDLE ? -1
                    : open(driver == DRIVER_HWTCON ? "/proc/hwtcon/cmd" : "/sys/class/graphics/fb0/power_state", O_WRONLY);

    auto const canvasFor = [](int t) -> vec2_t
    {
        return (t & 1) ? vec2_t { panel.height, panel.width } : vec2_t { panel.width, panel.height };
    };

    int rotation, turns;

    if (driver == DRIVER_KINDLE)
    {
        // A Kindle's framebuffer is upright as the reader is held for reading, and the
        // game is played with the reader on its side. EDUKE32_EINK_ROTATION is the
        // quarter turns to draw at.
        rotation = panel.rotation;
        turns    = env_int("EDUKE32_EINK_ROTATION", panel.width < panel.height, 0, 3);

        if (canvasFor(turns).x < canvasFor(turns).y)
            turns = (turns + 1) & 3;
    }
    else
    {
        // The game is played with the reader on its side: a quarter turn on from
        // upright, unless EDUKE32_EINK_ROTATION names the framebuffer rotation to read
        // upright at.
        rotation = env_int("EDUKE32_EINK_ROTATION", (panel.model.portrait + 1) & 3, 0, 3);
        turns    = model_turns(panel.model, panel.rotation, rotation);

        if (canvasFor(turns).x < canvasFor(turns).y)
        {
            rotation = (rotation + 1) & 3;
            turns    = model_turns(panel.model, panel.rotation, rotation);
        }
    }

    panel.canvasRotation = rotation;
    panel.turns          = turns;
    panel.canvas         = canvasFor(turns);

    char const *waveform = getenv("EDUKE32_EINK_WAVEFORM");
    // A Kindle is told which waveforms it may pick from, and picks the fast two-level
    // one for a picture that is black and white only. What number its other fast
    // waveform goes by differs between models, so that one is not on offer there.
    panel.waveform = driver == DRIVER_KINDLE ? WAVEFORM_AUTO : WAVEFORM_DU;
    panel.busy[UPDATE_FAST] = 260;
    if (waveform && !Bstrcasecmp(waveform, "a2") && driver != DRIVER_KINDLE)
    {
        panel.waveform = driver == DRIVER_HWTCON ? HWTCON_WAVEFORM_A2 : MXCFB_WAVEFORM_A2;
        panel.busy[UPDATE_FAST] = 120;
    }
    else if (waveform && !Bstrcasecmp(waveform, "du"))
        panel.waveform = WAVEFORM_DU;
    else if (waveform && !Bstrcasecmp(waveform, "auto"))
        panel.waveform = WAVEFORM_AUTO;

    // The grays for a picture that stands still, when EDUKE32_EINK_GRAYS asks for them.
    // The i.MX boards have a waveform for four of them that is nearly as quick as black
    // and white; the others get sixteen, which take longer, and a Kindle picks the
    // waveform itself. By default everything stays black and white.
    char const *grays = getenv("EDUKE32_EINK_GRAYS");
    int levels = 0;
    if (grays && *grays)
        levels = Batoi(grays);
    if (levels >= 16 || (levels >= 2 && driver != DRIVER_MXCFB))
        levels = 16;
    else if (levels >= 2)
        levels = 4;
    else
        levels = 0;

    panel.grayLevels = levels;
    if (levels == 4)
        panel.grayWaveform = !strcmp(model.name, "Kobo Libra 2") ? MXCFB_WAVEFORM_DU4 : MXCFB_WAVEFORM_GC4;
    else
        panel.grayWaveform = driver == DRIVER_KINDLE ? WAVEFORM_AUTO : driver == DRIVER_HWTCON ? HWTCON_WAVEFORM_GL16 : MXCFB_WAVEFORM_GL16;
    panel.busy[UPDATE_GRAY] = levels == 4 ? 300 : 500;
    panel.busy[UPDATE_FULL] = 500;
    panel.grayDelay = env_int("EDUKE32_EINK_GRAYDELAY", 600, 0, 60000);

    // The time the panel takes is measured unless it is given. A Kindle's call for that
    // differs between generations and is left alone.
    panel.measure = driver != DRIVER_KINDLE;
    if (getenv("EDUKE32_EINK_UPDATETIME"))
    {
        panel.busy[UPDATE_FAST] = env_int("EDUKE32_EINK_UPDATETIME", 260, 0, 5000);
        panel.measure = false;
    }

    // The game is asked for a picture this often at most. That is more often than the
    // panel shows one, so that what is sent when the panel is ready is fresh, and so
    // that the controls are read often enough.
    panel.interval = env_int("EDUKE32_EINK_INTERVAL", 50, 0, 5000);

    tone.lift    = env_int("EDUKE32_EINK_GAMMA", 160, 50, 400);
    tone.levels  = env_int("EDUKE32_EINK_LEVELS", 1, 0, 1);
    tone.sharpen = env_int("EDUKE32_EINK_SHARPEN", 60, 0, 400);
    tone.stale   = true;

    // The panel's grays are spaced evenly to the eye; dots mix black and white evenly
    // as light, which looks lighter. This takes the one to the other.
    float const grayGamma = env_int("EDUKE32_EINK_GRAYGAMMA", 180, 50, 400) / 100.f;
    for (int i = 0; i < 256; ++i)
        tone.toPanel[i] = (uint8_t)clamp((int)lrintf(powf(i / 255.f, 1.f / grayGamma) * 255.f), 0, 255);

    for (int i = 0; i < 256; ++i)
    {
        switch (panel.bpp)
        {
            case 8: fb_pixel[i] = i; break;
            case 16: fb_pixel[i] = ((i >> 3) << 11) | ((i >> 2) << 5) | (i >> 3); break;
            default: fb_pixel[i] = 0xff000000u | (i * 0x010101u); break;
        }
    }

    size_t const canvasBytes = (size_t)panel.canvas.x * panel.canvas.y;
    canvas_cur  = (uint8_t *)Xmalloc(canvasBytes);
    canvas_prev = (uint8_t *)Xmalloc(canvasBytes);
    canvas_gray = (uint8_t *)Xmalloc(canvasBytes);
    row_wide    = (uint8_t *)Xmalloc(panel.canvas.x);
    memset(canvas_cur, 0, canvasBytes);
    memset(canvas_prev, 0, canvasBytes);

    make_noise();

    grid.cols  = (panel.canvas.x + TILE - 1) / TILE;
    grid.rows  = (panel.canvas.y + TILE - 1) / TILE;
    grid.count = grid.cols * grid.rows;
    grid.tiles = (tile_t *)Xcalloc(grid.count, sizeof(tile_t));

    // nothing is in the panel's way yet
    uint32_t const now = now_ms();
    for (int i = 0; i < grid.count; ++i)
        grid.tiles[i].busyUntil = grid.tiles[i].sentAt = now;
    for (uint32_t &end : grid.inflight)
        end = now;

    for (int i = 0; i < 256; ++i)
        palette_gray[i] = i;

    LOG_F(INFO, "E-ink: %s with %s, %dx%d at %d bpp, rotation %d; playing at rotation %d (%d quarter turns).",
          panel.model.name, id, panel.width, panel.height, panel.bpp, panel.rotation, rotation, turns);

    return true;
}

void einkUninit(void)
{
    if (panel.driver == DRIVER_NONE)
        return;

    munmap(panel.pixels, panel.mapped);
    close(panel.fd);
    if (panel.powerfd >= 0)
        close(panel.powerfd);

    DO_FREE_AND_NULL(canvas_cur);
    DO_FREE_AND_NULL(canvas_prev);
    DO_FREE_AND_NULL(canvas_gray);
    DO_FREE_AND_NULL(row_wide);
    DO_FREE_AND_NULL(noise_rows);
    DO_FREE_AND_NULL(noise_dots);
    DO_FREE_AND_NULL(order_dots);
    DO_FREE_AND_NULL(frame_gray);
    DO_FREE_AND_NULL(frame_sharp);
    DO_FREE_AND_NULL(frame_last);
    DO_FREE_AND_NULL(grid.tiles);

    frame_alloc = 0;
    picture     = {};
    grid        = {};
    panel       = {};
}

vec2_t einkGetCanvasSize(void) { return panel.canvas; }

int32_t einkGetDefaultScale(void)
{
    // The engine draws no fewer than 200 lines.
    int const most = max(1, panel.canvas.y / 200);

    for (int scale = 1; scale < most; ++scale)
        if (panel.canvas.x / scale <= 512)
            return scale;

    return most;
}

// Makes the dither's thresholds by the void-and-cluster method: dots are put down one by
// one, each in the emptiest spot left, and the order they went down in is the order in
// which pixels turn white as the gray gets lighter. How empty a spot is, is the sum of
// what every dot adds around itself, less with distance; the pattern wraps around at its
// edges, so that it can be laid side by side.
static void make_noise(void)
{
    enum { CELLS = NOISE * NOISE, REACH = 6, START = CELLS / 10 };

    static float kernel[REACH * 2 + 1][REACH * 2 + 1];

    for (int dy = -REACH; dy <= REACH; ++dy)
        for (int dx = -REACH; dx <= REACH; ++dx)
            kernel[dy + REACH][dx + REACH] = expf(-(dx * dx + dy * dy) / (2.f * 1.5f * 1.5f));

    auto *const crowd = (float *)Xcalloc(CELLS, sizeof(float));
    auto *const kept  = (float *)Xcalloc(CELLS, sizeof(float));
    auto *const dots  = (uint8_t *)Xcalloc(CELLS, 1);
    auto *const first = (uint8_t *)Xcalloc(CELLS, 1);
    auto *const rank  = (uint16_t *)Xcalloc(CELLS, sizeof(uint16_t));

    auto const put = [&](int const cell, bool const on)
    {
        int const cx = cell % NOISE, cy = cell / NOISE;

        dots[cell] = on;

        for (int dy = -REACH; dy <= REACH; ++dy)
        {
            float *const       row = crowd + ((cy + dy) & (NOISE - 1)) * NOISE;
            float const *const k   = kernel[dy + REACH];

            for (int dx = -REACH; dx <= REACH; ++dx)
                row[(cx + dx) & (NOISE - 1)] += on ? k[dx + REACH] : -k[dx + REACH];
        }
    };

    // The dot in the tightest cluster, or the cell in the largest void.
    auto const find = [&](bool const dot) -> int
    {
        int   best = -1;
        float most = 0.f;

        for (int cell = 0; cell < CELLS; ++cell)
        {
            if (dots[cell] != dot)
                continue;

            if (best < 0 || (dot ? crowd[cell] > most : crowd[cell] < most))
                best = cell, most = crowd[cell];
        }

        return best;
    };

    // A tenth of the cells to start from, scattered, and the same on every run.
    uint32_t seed = 0x2545f491u;

    for (int count = 0; count < START;)
    {
        seed = seed * 1664525u + 1013904223u;

        int const cell = (seed >> 8) % CELLS;
        if (!dots[cell])
            put(cell, true), ++count;
    }

    // Even those out: move the dot in the tightest cluster to the largest void until
    // that is where it came from.
    for (int tries = 0; tries < CELLS * 8; ++tries)
    {
        int const cluster = find(true);
        put(cluster, false);

        int const gap = find(false);
        put(gap, true);

        if (gap == cluster)
            break;
    }

    memcpy(first, dots, CELLS);
    memcpy(kept, crowd, CELLS * sizeof(float));

    // The starting dots come first in the order, the most crowded of them last...
    for (int i = START - 1; i >= 0; --i)
    {
        int const cluster = find(true);
        put(cluster, false);
        rank[cluster] = i;
    }

    memcpy(dots, first, CELLS);
    memcpy(crowd, kept, CELLS * sizeof(float));

    // ...and then every other cell, each time the one in the largest void.
    for (int i = START; i < CELLS; ++i)
    {
        int const gap = find(false);
        put(gap, true);
        rank[gap] = i;
    }

    // A pixel is white when its gray is above the threshold. The thresholds stop a
    // little short of either end, as the regular pattern's do, so that what is all but
    // black or white comes out clean.
    static uint8_t level[2][NOISE][NOISE];

    for (int y = 0; y < NOISE; ++y)
    {
        for (int x = 0; x < NOISE; ++x)
        {
            level[0][y][x] = (uint8_t)(8 + rank[y * NOISE + x] * 240 / CELLS);
            level[1][y][x] = order_matrix[y & 3][x & 3];
        }
    }

    vec2_t const canvas = panel.canvas;

    noise_rows = (uint8_t *)Xmalloc((size_t)NOISE * canvas.x);

    for (int y = 0; y < NOISE; ++y)
        for (int x = 0; x < canvas.x; ++x)
            noise_rows[(size_t)y * canvas.x + x] = level[0][y][x & (NOISE - 1)];

    noise_dots = (uint32_t (*)[NOISE][256])Xmalloc(sizeof(uint32_t) * NOISE * NOISE * 256);
    order_dots = (uint32_t (*)[NOISE][256])Xmalloc(sizeof(uint32_t) * NOISE * NOISE * 256);

    for (int kind = 0; kind < 2; ++kind)
    {
        uint32_t (*const table)[NOISE][256] = kind ? order_dots : noise_dots;

        for (int y = 0; y < NOISE; ++y)
        {
            for (int x = 0; x < NOISE; ++x)
            {
                for (int gray = 0; gray < 256; ++gray)
                {
                    uint8_t four[4];

                    for (int i = 0; i < 4; ++i)
                        four[i] = gray > level[kind][y][(x + i) & (NOISE - 1)] ? 255 : 0;

                    memcpy(&table[y][x][gray], four, 4);
                }
            }
        }
    }

    Xfree(crowd);
    Xfree(kept);
    Xfree(dots);
    Xfree(first);
    Xfree(rank);
}

// Fills in the table that takes a palette index to a gray, for a frame whose darkest,
// middle and lightest grays are as given.
static void tone_build(int const lo, int const hi, int const mid)
{
    uint8_t curve[256];

    if (reading)
    {
        // Menus and other screens to read are light lettering on a dim picture, and dots
        // would eat the letters: there the picture goes dark and the letters white.
        for (int i = 0; i < 256; ++i)
            curve[i] = (uint8_t)clamp((i - 68) * 7 / 2, 0, 255);
    }
    else
    {
        // The game is made for a glowing screen in a dark room, and most of what it
        // draws is dark. Paper has less contrast to give, and dots make it less still.
        // So the grays the frame uses are spread over all of black to white, and the
        // dark end is lifted: by enough to bring the frame's middle gray near the
        // middle, and by no less than EDUKE32_EINK_GAMMA. Not all the way to the
        // middle, and not without limit: what is light in the frame, the numbers along
        // the bottom among it, needs something darker than itself to stand out from.
        float const range = (float)(hi - lo);
        float const half  = clamp((mid - lo) / range, 0.02f, 0.98f);
        float const least = 100.f / tone.lift;
        float const power = clamp(logf(0.4f) / logf(half), min(0.5f, least), least);

        for (int i = 0; i < 256; ++i)
            curve[i] = (uint8_t)clamp((int)lrintf(powf(clamp((i - lo) / range, 0.f, 1.f), power) * 255.f), 0, 255);
    }

    for (int i = 0; i < 256; ++i)
        tone.lut[i] = curve[palette_gray[i]];

    tone.lo    = lo;
    tone.hi    = hi;
    tone.mid   = mid;
    tone.stale = false;
}

// Looks at the grays a frame uses and makes the table for it anew when they have moved.
// A table that followed every small shift would change dots all over a picture that
// otherwise stands still, so it stays as it is until the frame is clearly different.
static void tone_measure(uint8_t const *frame, int const width, int const height)
{
    enum { SLACK = 10 };

    if (reading || !tone.levels)
    {
        if (tone.stale)
            tone_build(0, 255, 255);
        return;
    }

    uint32_t counts[256] = {};
    uint32_t total       = 0;

    // every other pixel of every other row is plenty
    for (int y = 0; y < height; y += 2)
    {
        uint8_t const *const row = frame + (size_t)y * width;

        for (int x = 0; x < width; x += 2)
            ++counts[palette_gray[row[x]]];

        total += (width + 1) >> 1;
    }

    // the grays that 1%, half and 99% of the frame are no lighter than
    int      lo = -1, mid = -1, hi = 255;
    uint32_t below = 0;

    for (int i = 0; i < 256; ++i)
    {
        below += counts[i];

        if (lo < 0 && below * 100 >= total)
            lo = i;
        if (mid < 0 && below * 2 >= total)
            mid = i;
        if (below * 100 >= total * 99)
        {
            hi = i;
            break;
        }
    }

    // Not so far that a frame of nothing but shadow turns to noise, or that a light
    // one loses what dark it has.
    lo = min(max(lo, 0), 64);
    hi = max(hi, lo + 64);
    mid = clamp(mid, lo, hi);

    if (tone.stale || klabs(lo - tone.lo) > SLACK || klabs(hi - tone.hi) > SLACK || klabs(mid - tone.mid) > SLACK)
        tone_build(lo, hi, mid);
}

void einkSetReading(bool const on)
{
    if (reading == on)
        return;

    reading    = on;
    tone.stale = true;
}

void einkSetPalette(uint8_t const *palette)
{
    if (!palette)
        return;

    for (int i = 0; i < 256; ++i)
    {
        // Mostly the brightest of the three colours rather than their weighted sum:
        // the game is fond of pure red and blue lettering on dark gray, which a
        // black-and-white photograph would lose.
        uint8_t const *const c = &palette[i * 4];
        int const luma   = (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8;
        int const bright = max(c[0], max(c[1], c[2]));

        palette_gray[i] = (bright * 3 + luma) >> 2;
    }

    tone.stale = true;
}

void einkRequestFullRefresh(void) { full_refresh = true; }

uint32_t einkGetFrameCount(void) { return frame_count; }

bool einkCanvasToWindow(vec2_t const canvas, vec2_t const window, vec2_t *const result)
{
    if (!picture.scale || !picture.width || !picture.height)
        return false;

    int const shownX = picture.width * picture.scale;
    int const shownY = picture.height * picture.scale;
    int const x      = canvas.x - picture.offset.x;
    int const y      = canvas.y - picture.offset.y;

    result->x = clamp(x * window.x / shownX, 0, window.x - 1);
    result->y = clamp(y * window.y / shownY, 0, window.y - 1);

    return x >= 0 && y >= 0 && x < shownX && y < shownY;
}

einktouchlayout_t einkGetTouchLayout(void)
{
    return panel.driver == DRIVER_KINDLE ? turns_layout(panel.turns) : model_layout(panel.model, panel.canvasRotation);
}

bool einkIsKindle(void) { return panel.driver == DRIVER_KINDLE; }

// Makes edges stand out before the picture is turned to dots, which blur them: every
// pixel moves away from the average of its four neighbours. Small differences are left
// as they are, or flat surfaces would get grainier.
static void sharpen(uint8_t const *__restrict src, uint8_t *__restrict dst, int const width, int const height, int const amount)
{
    enum { IGNORE = 16 };

    int const gain = amount * 256 / 400;

    memcpy(dst, src, width);
    memcpy(dst + (size_t)(height - 1) * width, src + (size_t)(height - 1) * width, width);

    for (int y = 1; y < height - 1; ++y)
    {
        uint8_t const *const s = src + (size_t)y * width;
        uint8_t *const       d = dst + (size_t)y * width;

        d[0]         = s[0];
        d[width - 1] = s[width - 1];

        for (int x = 1; x < width - 1; ++x)
        {
            int const here = s[x];
            int       diff = here * 4 - s[x - 1] - s[x + 1] - s[x - width] - s[x + width];

            diff = diff > IGNORE ? diff - IGNORE : diff < -IGNORE ? diff + IGNORE : 0;
            d[x] = (uint8_t)clamp(here + diff * gain / 256, 0, 255);
        }
    }
}

// Stretches a row of the frame to the canvas.
static void stretch_row(uint8_t const *src, int const width, int const scale)
{
    uint8_t *dst = row_wide;

    // the usual scale without a call for every pixel
    if (scale == 4)
    {
        for (int x = 0; x < width; ++x, dst += 4)
        {
            uint32_t const four = src[x] * 0x01010101u;
            memcpy(dst, &four, 4);
        }

        return;
    }

    for (int x = 0; x < width; ++x)
        for (int i = 0; i < scale; ++i)
            *dst++ = src[x];
}

// White where the gray is above the threshold. Written so that the compiler does many
// pixels at a time.
static void threshold_row(uint8_t *__restrict dst, uint8_t const *__restrict gray, uint8_t const *__restrict level, int const count)
{
    for (int i = 0; i < count; ++i)
        dst[i] = (uint8_t) - (gray[i] > level[i]);
}

// Scales the frame onto the canvas in black and white.
static void draw_picture(uint8_t const *frame, int const width, int const height)
{
    vec2_t const canvas = panel.canvas;
    int const    scale  = max(1, min(canvas.x / width, canvas.y / height));
    int const    shownX = min(width * scale, canvas.x);
    int const    shownY = min(height * scale, canvas.y);
    vec2_t const offset = { (canvas.x - shownX) >> 1, (canvas.y - shownY) >> 1 };

    if (picture.width != width || picture.height != height || picture.scale != scale)
    {
        picture.width  = width;
        picture.height = height;
        picture.scale  = scale;
        picture.offset = offset;

        // the border around the picture
        memset(canvas_cur, 0, (size_t)canvas.x * canvas.y);
        full_refresh = true;
    }

    size_t const pixels = (size_t)width * height;

    if (frame_alloc < pixels)
    {
        frame_gray  = (uint8_t *)Xrealloc(frame_gray, pixels);
        frame_sharp = (uint8_t *)Xrealloc(frame_sharp, pixels);
        frame_last  = (uint8_t *)Xrealloc(frame_last, pixels);
        frame_alloc = pixels;
    }

    tone_measure(frame, width, height);

    memcpy(frame_last, frame, pixels);

    {
        uint8_t const *const lut = tone.lut;
        uint8_t *__restrict  out = frame_gray;

        for (size_t i = 0; i < pixels; ++i)
            out[i] = lut[frame[i]];
    }

    picture.gray = frame_gray;

    if (!reading && tone.sharpen > 0 && width > 2 && height > 2)
    {
        sharpen(frame_gray, frame_sharp, width, height, tone.sharpen);
        picture.gray = frame_sharp;
    }

    if (scale > 4)
    {
        for (int row = 0; row * scale < shownY; ++row)
        {
            stretch_row(picture.gray + (size_t)row * width, shownX / scale, scale);

            for (int y = row * scale; y < min((row + 1) * scale, shownY); ++y)
            {
                int const cy = offset.y + y;

                threshold_row(canvas_cur + (size_t)cy * canvas.x + offset.x, row_wide,
                              noise_rows + (size_t)(cy & (NOISE - 1)) * canvas.x + offset.x, shownX);
            }
        }

        return;
    }

    for (int y = 0; y < shownY; ++y)
    {
        int const            cy  = offset.y + y;
        uint8_t const *const src = picture.gray + (size_t)(y / scale) * width;
        uint32_t const (*const dots)[256] = (reading ? order_dots : noise_dots)[cy & (NOISE - 1)];
        uint8_t *            dst = canvas_cur + (size_t)cy * canvas.x + offset.x;
        int                  cx  = offset.x;
        int                  x   = 0;

        // Four screen pixels at a time. What spills over lands where the next game
        // pixel goes, so the last few are left to the careful loop below.
        for (; x < width - 4; ++x, dst += scale, cx += scale)
            memcpy(dst, &dots[cx & (NOISE - 1)][src[x]], 4);

        for (; x < width; ++x)
        {
            for (int i = 0; i < scale; ++i, ++cx)
                *dst++ = (uint8_t)dots[cx & (NOISE - 1)][src[x]];
        }
    }
}

// Draws the picture last given to draw_picture() onto the gray canvas, in the few grays
// the panel has, with dots of neighbouring grays for what lies between them.
static void draw_gray(void)
{
    vec2_t const canvas = panel.canvas;
    int const    scale  = picture.scale;
    int const    shownX = min(picture.width * scale, canvas.x);
    int const    shownY = min(picture.height * scale, canvas.y);
    vec2_t const offset = picture.offset;

    // For every gray the step below it, and how far it is on the way to the next.
    int const levels = panel.grayLevels;
    int const step   = 255 / (levels - 1);
    uint8_t   below[256], rest[256];

    for (int i = 0; i < 256; ++i)
    {
        int const value = tone.toPanel[i] * (levels - 1);

        below[i] = (uint8_t)((value / 255) * step);
        rest[i]  = (uint8_t)(value % 255);
    }

    memset(canvas_gray, 0, (size_t)canvas.x * canvas.y);

    for (int row = 0; row * scale < shownY; ++row)
    {
        stretch_row(picture.gray + (size_t)row * picture.width, shownX / scale, scale);

        for (int y = row * scale; y < min((row + 1) * scale, shownY); ++y)
        {
            int const            cy    = offset.y + y;
            uint8_t *const       dst   = canvas_gray + (size_t)cy * canvas.x + offset.x;
            uint8_t const *const level = noise_rows + (size_t)(cy & (NOISE - 1)) * canvas.x + offset.x;

            for (int x = 0; x < shownX; ++x)
            {
                uint8_t const gray = row_wide[x];
                dst[x] = (uint8_t)(below[gray] + (rest[gray] > level[x] ? step : 0));
            }
        }
    }

    einkTouchDraw(canvas_gray, canvas.x, canvas.y);
}

struct canvasrect_t
{
    int x0, y0, x1, y1;  // x1 and y1 are one past the end
};

// Marks the tiles of the canvas that differ from what the panel was sent, and returns
// how many there are.
static int find_changes(void)
{
    vec2_t const canvas = panel.canvas;
    int          count  = 0;

    for (int i = 0; i < grid.count; ++i)
        grid.tiles[i].changed = false;

    for (int y = 0; y < canvas.y; ++y)
    {
        uint8_t const *const cur  = canvas_cur + (size_t)y * canvas.x;
        uint8_t const *const prev = canvas_prev + (size_t)y * canvas.x;

        if (!memcmp(cur, prev, canvas.x))
            continue;

        tile_t *const row = grid.tiles + (y / TILE) * grid.cols;

        for (int col = 0; col < grid.cols; ++col)
        {
            if (row[col].changed)
                continue;

            int const x0 = col * TILE;

            if (memcmp(cur + x0, prev + x0, min<int>(TILE, canvas.x - x0)))
            {
                row[col].changed = true;
                ++count;
            }
        }
    }

    return count;
}

// Gathers the picked tiles into as few rectangles as a simple sweep finds, at most
// `most` of them, and unpicks the tiles it took. Returns how many there are. Picked
// tiles that are left over, which takes a screen far larger than any reader's, have to
// wait for another time.
static int gather_rects(canvasrect_t *rects, int const most)
{
    vec2_t const canvas = panel.canvas;
    int          count  = 0;

    for (int row = 0; row < grid.rows && count < most; ++row)
    {
        for (int col = 0; col < grid.cols && count < most; ++col)
        {
            if (!grid.tiles[row * grid.cols + col].pick)
                continue;

            // as far right as the picked tiles go, then down for as long as all of
            // that width is picked
            int right = col + 1;
            while (right < grid.cols && grid.tiles[row * grid.cols + right].pick)
                ++right;

            int bottom = row + 1;
            for (; bottom < grid.rows; ++bottom)
            {
                bool all = true;
                for (int i = col; i < right && all; ++i)
                    all = grid.tiles[bottom * grid.cols + i].pick;
                if (!all)
                    break;
            }

            for (int y = row; y < bottom; ++y)
                for (int x = col; x < right; ++x)
                    grid.tiles[y * grid.cols + x].pick = false;

            rects[count++] = { col * TILE, row * TILE, min(right * TILE, canvas.x), min(bottom * TILE, canvas.y) };
        }
    }

    return count;
}

// Where a canvas pixel lies in the framebuffer.
static inline vec2_t canvas_to_fb(int const x, int const y)
{
    switch (panel.turns)
    {
        case 1: return { panel.width - 1 - y, x };
        case 2: return { panel.width - 1 - x, panel.height - 1 - y };
        case 3: return { y, panel.height - 1 - x };
        default: return { x, y };
    }
}

template <typename T>
static void copy_block(uint8_t const *from, canvasrect_t const &block)
{
    vec2_t const canvas = panel.canvas;

    // The framebuffer address of a pixel is linear in its canvas position.
    vec2_t const origin = canvas_to_fb(0, 0);
    vec2_t const alongX = canvas_to_fb(1, 0);
    vec2_t const alongY = canvas_to_fb(0, 1);

    ptrdiff_t const stepX = (alongX.y - origin.y) * (ptrdiff_t)panel.stride + (alongX.x - origin.x) * (ptrdiff_t)sizeof(T);
    ptrdiff_t const stepY = (alongY.y - origin.y) * (ptrdiff_t)panel.stride + (alongY.x - origin.x) * (ptrdiff_t)sizeof(T);

    uint8_t *const base = panel.pixels + origin.y * (ptrdiff_t)panel.stride + origin.x * (ptrdiff_t)sizeof(T);

    for (int y = block.y0; y < block.y1; ++y)
    {
        uint8_t const *src = from + (size_t)y * canvas.x + block.x0;
        uint8_t *      dst = base + y * stepY + block.x0 * stepX;

        for (int x = block.x0; x < block.x1; ++x, dst += stepX)
            *(T *)dst = (T)fb_pixel[*src++];
    }
}

// Copies part of a canvas into the framebuffer, turned. It goes block by block so that
// both sides stay in the processor's cache when the turn makes one of them jump rows.
static void copy_to_framebuffer(uint8_t const *from, canvasrect_t const &rect)
{
    enum { BLOCK = 32 };

    for (int by = rect.y0; by < rect.y1; by += BLOCK)
    {
        for (int bx = rect.x0; bx < rect.x1; bx += BLOCK)
        {
            canvasrect_t const block = { bx, by, min(bx + BLOCK, rect.x1), min(by + BLOCK, rect.y1) };

            switch (panel.bpp)
            {
                case 8: copy_block<uint8_t>(from, block); break;
                case 16: copy_block<uint16_t>(from, block); break;
                default: copy_block<uint32_t>(from, block); break;
            }
        }
    }
}

// A Kindle's update call. Every generation's struct is 32-bit words and starts alike;
// what is not set here stays zero: flags, dithering, the alternative buffer.
static int kindle_update(einkrect_t const &region, uint32_t const waveform, uint32_t const mode)
{
    for (;;)
    {
        uint32_t const size = kindle_sizes[panel.kindleSize];
        uint32_t       data[24] = { region.top, region.left, region.width, region.height, waveform, mode, panel.marker };

        switch (size)
        {
            case 0x48:
                // Kindle Touch to Oasis 1: the waveforms to pick from for black-and-white
                // and for gray content, then the temperature.
                data[7] = WAVEFORM_DU;
                data[8] = WAVEFORM_GC16_FAST;
                data[9] = TEMP_USE_AUTO;
                break;
            case 0x60:
                // MediaTek Kindles, the Paperwhite 5 and later: as Kobo's, and after the
                // buffer two words of swipe data and then the two waveforms.
                data[7]  = TEMP_USE_AMBIENT;
                data[20] = WAVEFORM_DU;
                data[21] = WAVEFORM_GC16;
                break;
            default:
                // Paperwhite 4 and Basic 3 (0x50), Oasis 2 and 3 (0x58): as Kobo's, and
                // the two waveforms after the buffer.
                data[7]  = TEMP_USE_AMBIENT;
                data[18] = WAVEFORM_DU;
                data[19] = WAVEFORM_GC16;
                break;
        }

        int const result = ioctl(panel.fd, SEND_UPDATE | (size << 16), data);

        if (result >= 0 || panel.tried || panel.kindleSize + 1 >= (int)ARRAY_SIZE(kindle_sizes))
        {
            // Once one has worked, or none has, there is no more trying.
            panel.tried = true;
            return result;
        }

        ++panel.kindleSize;
    }
}

// Timing the panel. The driver can be asked to wait until an update is on the glass,
// which says how long the panel takes at the temperature it is at. The wait is long, and
// on some boards (the Libra 2 among them) it is known to give up now and then after
// five seconds, so a thread of its own does the waiting: one update at a time, whichever
// comes along when it is free.
static struct
{
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t  wake = PTHREAD_COND_INITIALIZER;
    bool            started, posted;
    int             fd;
    uint32_t        marker, sentAt;
    int             kind;

    std::atomic<bool>     waiting;
    std::atomic<uint32_t> took[UPDATE_KINDS];  // the last time found for each kind; 0 once read
} timing;

static void *timing_thread(void *)
{
    for (;;)
    {
        pthread_mutex_lock(&timing.lock);
        while (!timing.posted)
            pthread_cond_wait(&timing.wake, &timing.lock);

        timing.posted = false;

        int const      fd     = timing.fd;
        int const      kind   = timing.kind;
        uint32_t const sentAt = timing.sentAt;
        uint32_t       data[2] = { timing.marker, 0 };
        pthread_mutex_unlock(&timing.lock);

        uint32_t const asked  = now_ms();
        int const      result = ioctl(fd, WAIT_FOR_UPDATE_COMPLETE, data);
        uint32_t const done   = now_ms();

        // A call that comes back at once found the update finished already, or never
        // knew it; one that took seconds gave up.
        if (result >= 0 && done - asked >= 30 && done - sentAt >= 60 && done - sentAt <= 1500)
            timing.took[kind].store(done - sentAt);

        timing.waiting.store(false);
    }

    return nullptr;
}

// Hands the update just sent to the timing thread, if it is free.
static void timing_post(updatekind_t const kind, uint32_t const sentAt)
{
    if (!panel.measure || kind == UPDATE_FULL || timing.waiting.exchange(true))
        return;

    pthread_mutex_lock(&timing.lock);

    if (!timing.started)
    {
        pthread_t      thread;
        pthread_attr_t attr;

        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        timing.started = !pthread_create(&thread, &attr, timing_thread, nullptr);
        pthread_attr_destroy(&attr);

        if (!timing.started)
        {
            panel.measure = false;
            timing.waiting.store(false);
            pthread_mutex_unlock(&timing.lock);
            return;
        }
    }

    timing.fd     = panel.fd;
    timing.marker = panel.marker;
    timing.sentAt = sentAt;
    timing.kind   = kind;
    timing.posted = true;

    pthread_cond_signal(&timing.wake);
    pthread_mutex_unlock(&timing.lock);
}

// Takes what the timing thread found into the times tiles are left alone for.
static void timing_collect(void)
{
    // what is added for the time between asking for an update and the panel starting
    enum { MARGIN = 10 };

    for (int kind = 0; kind < UPDATE_KINDS; ++kind)
    {
        uint32_t const took = timing.took[kind].exchange(0);
        if (!took)
            continue;

        static uint32_t told[UPDATE_KINDS];
        uint32_t &      busy = panel.busy[kind];

        busy = clamp<uint32_t>((busy * 3 + took + MARGIN + 2) / 4, 80, 1000);

        if (!told[kind] || klabs((int)(busy - told[kind])) >= 25)
        {
            told[kind] = busy;
            LOG_F(INFO, "E-ink: the screen takes about %u ms over %s update.", busy, kind == UPDATE_GRAY ? "a gray" : "a black-and-white");
        }
    }
}

// Makes the panel show the given part of the framebuffer. The details follow what
// KOReader and FBInk found the readers' own software to do.
static void refresh(canvasrect_t const &rect, updatekind_t const kind)
{
    // the rectangle in the framebuffer's own coordinates
    vec2_t const a = canvas_to_fb(rect.x0, rect.y0);
    vec2_t const b = canvas_to_fb(rect.x1 - 1, rect.y1 - 1);

    int left   = min(a.x, b.x);
    int top    = min(a.y, b.y);
    int right  = max(a.x, b.x) + 1;
    int bottom = max(a.y, b.y) + 1;

    // hwtcon sometimes cuts a region a pixel short, so it gets a coarser grid.
    int const snap = panel.driver == DRIVER_HWTCON ? 16 : 1;

    left   = left / snap * snap;
    top    = top / snap * snap;
    right  = min((right + snap - 1) / snap * snap, panel.width);
    bottom = min((bottom + snap - 1) / snap * snap, panel.height);

    // Some kernels crash on degenerate regions.
    if (right - left <= 1 || bottom - top <= 1)
        return;

    einkrect_t const region = { (uint32_t)top, (uint32_t)left, (uint32_t)(right - left), (uint32_t)(bottom - top) };

    if (++panel.marker == 0)
        panel.marker = 1;

    uint32_t const waveform = kind == UPDATE_FULL ? (uint32_t)WAVEFORM_GC16 : kind == UPDATE_GRAY ? panel.grayWaveform : panel.waveform;
    uint32_t const mode     = kind == UPDATE_FULL ? UPDATE_MODE_FULL : UPDATE_MODE_PARTIAL;
    uint32_t const sentAt   = now_ms();
    int            result;

    if (panel.driver == DRIVER_KINDLE)
        result = kindle_update(region, waveform, mode);
    else if (panel.driver == DRIVER_MXCFB)
    {
        if (panel.powerfd >= 0)
            (void)!pwrite(panel.powerfd, "1,0", 3, 0);

        mxcfbupdate_t data = {};
        data.region        = region;
        data.waveform_mode = waveform;
        data.update_mode   = mode;
        data.update_marker = panel.marker;
        data.temp          = TEMP_USE_AMBIENT;

        result = ioctl(panel.fd, MXCFB_SEND_UPDATE_V2, &data);
    }
    else
    {
        if (panel.powerfd >= 0)
            (void)!pwrite(panel.powerfd, "fiti_power 1", 12, 0);

        hwtconupdate_t data = {};
        data.region        = region;
        data.waveform_mode = waveform;
        data.update_mode   = mode;
        data.update_marker = panel.marker;

        result = ioctl(panel.fd, HWTCON_SEND_UPDATE, &data);

        // Waiting for the driver to take it in does nothing for the fast kind.
        if (kind != UPDATE_FAST)
            ioctl(panel.fd, HWTCON_WAIT_FOR_UPDATE_SUBMISSION, &panel.marker);
    }

    if (result < 0)
    {
        static int complaints;
        if (complaints < 5)
        {
            ++complaints;
            LOG_F(ERROR, "E-ink: screen refresh failed: %s.", strerror(errno));
        }
    }
    else
        timing_post(kind, sentAt);

    if (g_einkLog)
    {
        static char const *const names[] = { "fast", "gray", "full" };
        LOG_F(INFO, "E-ink: %s update %ux%u at %u,%u.", names[kind], region.width, region.height, region.left, region.top);
    }
}

// How many more updates the panel can be given now.
static int updates_left(uint32_t const now)
{
    int left = 0;

    for (uint32_t const end : grid.inflight)
        left += !time_before(now, end);

    return left;
}

// Puts part of a canvas into the framebuffer and notes what that means for the tiles
// under it.
static void put_rect(canvasrect_t const &rect, updatekind_t const kind, uint32_t const now)
{
    vec2_t const canvas = panel.canvas;

    copy_to_framebuffer(kind == UPDATE_GRAY ? canvas_gray : canvas_cur, rect);

    for (int row = rect.y0 / TILE; row * TILE < rect.y1; ++row)
    {
        for (int col = rect.x0 / TILE; col * TILE < rect.x1; ++col)
        {
            tile_t &tile = grid.tiles[row * grid.cols + col];

            tile.busyUntil = now + panel.busy[kind];
            tile.sentAt    = now;
            tile.gray      = kind == UPDATE_GRAY;
            tile.changed   = false;
        }
    }

    // The gray picture is the black-and-white one the panel was sent before, shown
    // another way; what counts as sent stays what it was.
    if (kind == UPDATE_GRAY)
        return;

    for (int y = rect.y0; y < rect.y1; ++y)
    {
        size_t const at = (size_t)y * canvas.x + rect.x0;
        memcpy(canvas_prev + at, canvas_cur + at, rect.x1 - rect.x0);
    }
}

// Has the panel show part of the framebuffer, and counts that among what it is busy with.
static void send_update(canvasrect_t const &rect, updatekind_t const kind, uint32_t const now)
{
    refresh(rect, kind);

    for (uint32_t &end : grid.inflight)
    {
        if (!time_before(now, end))
        {
            end = now + panel.busy[kind];
            break;
        }
    }
}

// Sends the picked tiles. Returns how many updates that took.
//
// Tiles that lie together go as an update of their own when there are no more than a
// couple of such groups: that keeps an update small when little changes. Otherwise, or
// when `joined` asks for it, all go as one update that spans them. What lies between
// them is as the panel has it already, and the panel leaves alone what does not change,
// so that costs it nothing; every update does cost the driver some work, though.
static int send_picked(updatekind_t const kind, uint32_t const now, bool joined)
{
    static canvasrect_t rects[128];

    int const room = updates_left(now);
    if (room <= 0)
        return 0;

    int const count = gather_rects(rects, ARRAY_SIZE(rects));
    if (count <= 0)
        return 0;

    joined |= count > min<int>(MAX_RECTS, room);

    canvasrect_t all = rects[0];

    for (int i = 0; i < count; ++i)
    {
        put_rect(rects[i], kind, now);

        if (!joined)
            send_update(rects[i], kind, now);

        all = { min(all.x0, rects[i].x0), min(all.y0, rects[i].y0), max(all.x1, rects[i].x1), max(all.y1, rects[i].y1) };
    }

    if (!joined)
        return count;

    send_update(all, kind, now);
    return 1;
}

static void show(uint8_t const *frame, int const width, int const height)
{
    uint32_t const started = now_ms();

    timing_collect();

    // While the panel is busy with every tile, as it is after a picture in which
    // everything moved, nothing can be sent, and a picture drawn now would be stale by
    // the time one can. The game goes on to its next frame.
    if (!full_refresh && picture.scale)
    {
        uint32_t wait = UINT32_MAX;

        for (int i = 0; i < grid.count; ++i)
            wait = time_before(started, grid.tiles[i].busyUntil) ? min(wait, grid.tiles[i].busyUntil - started) : 0;

        if (wait > panel.interval / 2)
            return;

        if (wait)
            usleep(wait * 1000);
    }

    // A game that stands still hands over the same frame again and again. Then there is
    // nothing to draw, and nothing to look for unless tiles are still waiting their turn.
    bool const same = !full_refresh && picture.scale && !tone.stale && picture.width == width && picture.height == height
                      && controls_last == einkTouchDrawSerial() && !memcmp(frame, frame_last, (size_t)width * height);

    if (!same)
    {
        draw_picture(frame, width, height);
        einkTouchDraw(canvas_cur, panel.canvas.x, panel.canvas.y);
        controls_last = einkTouchDrawSerial();
    }

    uint32_t const drawn = now_ms();

    if (full_refresh)
    {
        // nothing is in the panel's way that a flash does not wipe out
        for (uint32_t &end : grid.inflight)
            end = drawn;

        canvasrect_t const whole = { 0, 0, panel.canvas.x, panel.canvas.y };

        put_rect(whole, UPDATE_FULL, drawn);
        send_update(whole, UPDATE_FULL, drawn);

        grid.pending = 0;
        full_refresh = false;
        first_update = false;
        return;
    }

    int const changed = same && !grid.pending ? 0 : find_changes();
    uint32_t  now     = now_ms();
    int       sent    = 0;
    int       ready   = 0;

    if (changed)
    {
        uint32_t wait = 0;  // until the panel is done with every tile that changed

        for (int i = 0; i < grid.count; ++i)
        {
            tile_t &tile = grid.tiles[i];

            tile.pick = tile.changed && !time_before(now, tile.busyUntil);
            ready    += tile.pick;

            if (tile.changed && !tile.pick)
                wait = max(wait, tile.busyUntil - now);
        }

        // When most of the screen has changed, the view is moving, and a picture pieced
        // together from tiles of different moments is hard to read: it goes as one or
        // waits. Where little changes, every tile goes as soon as the panel takes it.
        bool const most = changed * 2 >= grid.count;

        if (most && ready < changed)
        {
            if (wait <= panel.interval / 2)
            {
                usleep(wait * 1000);
                now = now_ms();

                for (int i = 0; i < grid.count; ++i)
                    grid.tiles[i].pick = grid.tiles[i].changed;
                ready = changed;
            }
            else
                ready = 0;
        }

        if (ready)
            sent = send_picked(UPDATE_FAST, now, most);
    }

    uint32_t const fast = now_ms();

    // What has stood still for a while gets its grays. Not along with black and white,
    // though: the driver may join updates that touch into one, and that one would be
    // of the slower kind.
    int grays = 0;

    if (!sent && panel.grayLevels)
    {
        int wanted = 0;

        for (int i = 0; i < grid.count; ++i)
        {
            tile_t &tile = grid.tiles[i];

            tile.pick = !tile.changed && !tile.gray && !time_before(now, tile.busyUntil) && now - tile.sentAt >= panel.grayDelay;
            wanted   += tile.pick;
        }

        if (wanted && updates_left(now))
        {
            draw_gray();
            grays = send_picked(UPDATE_GRAY, now, true);
        }
    }

    grid.pending = 0;
    for (int i = 0; i < grid.count; ++i)
        grid.pending += grid.tiles[i].changed;

    if (g_einkLog && (sent || grays || changed))
        LOG_F(INFO, "E-ink: frame took %u ms: %u to draw, %u to compare and send; %d of %d tiles changed, %d ready, %d fast and %d gray updates.",
              now_ms() - started, drawn - started, fast - drawn, changed, grid.count, ready, sent, grays);
}

// Black text on the canvas in the engine's 8x8 font. Returns the line after the last.
static int draw_text(int const left, int top, char const *text, int const scale)
{
    extern char textfont[2048];

    vec2_t const canvas  = panel.canvas;
    int const    columns = max(8, (canvas.x - left * 2) / (8 * scale));

    while (*text)
    {
        // a line: up to the next line break, or the last space that still fits
        int len = 0, lastSpace = -1;

        while (text[len] && text[len] != '\n' && len < columns)
        {
            if (text[len] == ' ')
                lastSpace = len;
            ++len;
        }

        int next = len;

        if (text[len] == '\n')
            next = len + 1;
        else if (text[len] && lastSpace > 0)
            len = lastSpace, next = lastSpace + 1;

        for (int i = 0; i < len; ++i)
        {
            for (int row = 0; row < 8; ++row)
            {
                uint8_t const bits = textfont[((uint8_t)text[i] << 3) + row];

                for (int col = 0; col < 8; ++col)
                {
                    if (!(bits & (0x80 >> col)))
                        continue;

                    int const x = left + (i * 8 + col) * scale;
                    int const y = top + row * scale;

                    if (x + scale > canvas.x || y + scale > canvas.y)
                        continue;

                    for (int line = 0; line < scale; ++line)
                        memset(canvas_cur + (size_t)(y + line) * canvas.x + x, 0, scale);
                }
            }
        }

        text += next;
        top  += 12 * scale;
    }

    return top;
}

void einkMessage(char const *title, char const *text)
{
    if (!einkInit())
        return;

    einkTouchInit();

    vec2_t const canvas = panel.canvas;
    size_t const bytes  = (size_t)canvas.x * canvas.y;
    int const    scale  = max(2, canvas.x / 480);
    int const    left   = canvas.x / 16;

    memset(canvas_cur, 255, bytes);

    int top = canvas.y / 8;
    top     = draw_text(left, top, title ? title : "", scale + 1) + 8 * scale;
    top     = draw_text(left, top, text ? text : "", scale) + 16 * scale;
    draw_text(left, top, "Tap the screen to go on.", scale);

    canvasrect_t const whole = { 0, 0, canvas.x, canvas.y };
    uint32_t const     now   = now_ms();

    put_rect(whole, UPDATE_FULL, now);
    send_update(whole, UPDATE_FULL, now);

    // the next frame lays the picture out afresh, border and all
    picture      = {};
    full_refresh = true;

    einkTouchWait(60000);
}

void einkPresent(uint8_t const *frame, int32_t const width, int32_t const height)
{
    if (panel.driver == DRIVER_NONE || !frame || width <= 0 || height <= 0)
        return;

    // The panel shows a few pictures a second, and drawing many more than that only
    // drains the battery. The game still has to come round often enough to read the
    // controls and to have a fresh picture when the panel is ready for one.
    if (!first_update)
    {
        uint32_t const now   = now_ms();
        uint32_t const since = now - last_present;
        uint32_t       pause = since < panel.interval ? panel.interval - since : 0;

        // When the panel is busy with all of the screen, the picture that counts is the
        // one it gets the moment it is done: be there for that.
        uint32_t wait = UINT32_MAX;

        for (int i = 0; i < grid.count; ++i)
            wait = time_before(now, grid.tiles[i].busyUntil) ? min(wait, grid.tiles[i].busyUntil - now) : 0;

        if (wait)
            pause = min(pause, wait);

        if (pause)
            usleep(pause * 1000);
    }

    last_present = now_ms();
    ++frame_count;
    show(frame, width, height);
}

#endif  // EDUKE32_EINK
