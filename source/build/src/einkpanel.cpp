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
// The game's frame is scaled up by a whole number, turned to pure black and white with an
// ordered dither, and sent with the fast two-level waveform, which is the only one quick
// enough for moving pictures.

#include "eink.h"

#ifdef EDUKE32_EINK

#include "baselayer.h"
#include "timer.h"

#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

bool g_einkLog;

enum
{
    MXCFB_SEND_UPDATE_V2 = 0x4048462e,
    // the update call without the size of its struct, which goes in bits 16 and up
    SEND_UPDATE = 0x4000462e,
    HWTCON_SEND_UPDATE = 0x4024462e,
    HWTCON_WAIT_FOR_UPDATE_SUBMISSION = 0x40044637,

    UPDATE_MODE_PARTIAL = 0,
    UPDATE_MODE_FULL = 1,

    WAVEFORM_DU = 1,
    WAVEFORM_GC16 = 2,
    WAVEFORM_GC16_FAST = 3,
    MXCFB_WAVEFORM_A2 = 4,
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
    uint32_t waveform;
    uint32_t interval;  // the least time between two updates, in ms
} panel;

// The canvas: what the panel shows (prev) and what it should show next (cur), one byte
// per pixel, 0 or 255.
static uint8_t *canvas_cur, *canvas_prev;

// Where the picture sits on the canvas.
static struct
{
    int width, height;  // of the frame
    int scale;
    vec2_t offset;
} picture;

// The palette as shades of gray, and for every shade the dots it dithers to: one table
// for each row of the dither and each column a game pixel can start at, holding four
// screen pixels in a row.
static uint8_t  palette_gray[256];
static uint32_t patterns[4][4][256];
static bool     reading = true;

static void build_patterns(void);

static uint32_t last_present;
static uint32_t frame_count;
static bool first_update = true;
static bool full_refresh = true;

// A 4x4 ordered dither. A game pixel covers a block of screen pixels, so the pattern is
// finer than the picture and reads as gray.
static uint8_t const dither_matrix[4][4] = {
    {   8, 136,  40, 168 },
    { 200,  72, 232, 104 },
    {  56, 184,  24, 152 },
    { 248, 120, 216,  88 },
};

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
    if (waveform && !Bstrcasecmp(waveform, "a2") && driver != DRIVER_KINDLE)
        panel.waveform = driver == DRIVER_HWTCON ? HWTCON_WAVEFORM_A2 : MXCFB_WAVEFORM_A2;
    else if (waveform && !Bstrcasecmp(waveform, "du"))
        panel.waveform = WAVEFORM_DU;
    else if (waveform && !Bstrcasecmp(waveform, "auto"))
        panel.waveform = WAVEFORM_AUTO;

    // 12 pictures a second at most; fewer when drawing one takes longer than this
    panel.interval = env_int("EDUKE32_EINK_INTERVAL", 80, 0, 5000);

    size_t const canvasBytes = (size_t)panel.canvas.x * panel.canvas.y;
    canvas_cur  = (uint8_t *)Xmalloc(canvasBytes);
    canvas_prev = (uint8_t *)Xmalloc(canvasBytes);
    memset(canvas_cur, 0, canvasBytes);
    memset(canvas_prev, 0, canvasBytes);

    for (int i = 0; i < 256; ++i)
        palette_gray[i] = i;
    build_patterns();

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

    panel = {};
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

static void build_patterns(void)
{
    // The game is made for a glowing screen in a dark room. Paper has less contrast to
    // give, so in play the dark end is lifted; EDUKE32_EINK_GAMMA is that lift in
    // hundredths. Menus and other screens to read are light lettering on a dim picture,
    // and dots would eat the letters: there the picture goes dark and the letters white.
    static float   gamma;
    static uint8_t curve[2][256];

    if (gamma == 0.f)
    {
        gamma = env_int("EDUKE32_EINK_GAMMA", 160, 50, 400) / 100.f;

        for (int i = 0; i < 256; ++i)
        {
            curve[0][i] = (uint8_t)clamp((int)lrintf(powf(i / 255.f, 1.f / gamma) * 255.f), 0, 255);
            curve[1][i] = (uint8_t)clamp((i - 68) * 7 / 2, 0, 255);
        }
    }

    uint8_t const *const shade = curve[reading];

    for (int i = 0; i < 256; ++i)
    {
        uint8_t const gray = shade[palette_gray[i]];

        for (int row = 0; row < 4; ++row)
        {
            uint8_t dots[8];

            for (int col = 0; col < 8; ++col)
                dots[col] = gray > dither_matrix[row][col & 3] ? 255 : 0;

            for (int start = 0; start < 4; ++start)
                memcpy(&patterns[row][start][i], dots + start, 4);
        }
    }
}

void einkSetReading(bool const on)
{
    if (reading == on)
        return;

    reading = on;
    build_patterns();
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

    build_patterns();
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

    for (int y = 0; y < shownY; ++y)
    {
        int const            cy        = offset.y + y;
        uint8_t const *const src       = frame + (y / scale) * width;
        uint32_t const (*const dots)[256] = patterns[cy & 3];
        uint8_t *            dst       = canvas_cur + (size_t)cy * canvas.x + offset.x;
        int                  cx        = offset.x;
        int                  x         = 0;

        // Four screen pixels at a time while a game pixel is no wider than that. What
        // spills over lands where the next game pixel goes, so the last few are left
        // to the careful loop below.
        if (scale <= 4)
        {
            for (; x < width - 4; ++x, dst += scale, cx += scale)
                memcpy(dst, &dots[cx & 3][src[x]], 4);
        }

        for (; x < width; ++x)
        {
            for (int i = 0; i < scale; ++i, ++cx)
                *dst++ = (uint8_t)dots[cx & 3][src[x]];
        }
    }
}

struct canvasrect_t
{
    int x0, y0, x1, y1;  // x1 and y1 are one past the end
};

// The part of the canvas that differs from what the panel shows.
static bool find_changes(canvasrect_t *const rect)
{
    vec2_t const canvas = panel.canvas;
    int          y0 = -1, y1 = -1;

    for (int y = 0; y < canvas.y; ++y)
    {
        if (memcmp(canvas_cur + (size_t)y * canvas.x, canvas_prev + (size_t)y * canvas.x, canvas.x))
        {
            if (y0 < 0)
                y0 = y;
            y1 = y + 1;
        }
    }

    if (y0 < 0)
        return false;

    int x0 = canvas.x, x1 = 0;

    for (int y = y0; y < y1; ++y)
    {
        uint8_t const *const cur  = canvas_cur + (size_t)y * canvas.x;
        uint8_t const *const prev = canvas_prev + (size_t)y * canvas.x;

        int left = 0;
        while (left < x0 && cur[left] == prev[left])
            ++left;
        x0 = min(x0, left);

        int right = canvas.x;
        while (right > x1 && cur[right - 1] == prev[right - 1])
            --right;
        x1 = max(x1, right);
    }

    *rect = { x0, y0, x1, y1 };
    return x1 > x0;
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
static void copy_block(canvasrect_t const &block, T const black, T const white)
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
        uint8_t const *src = canvas_cur + (size_t)y * canvas.x + block.x0;
        uint8_t *      dst = base + y * stepY + block.x0 * stepX;

        for (int x = block.x0; x < block.x1; ++x, dst += stepX)
            *(T *)dst = *src++ ? white : black;
    }
}

// Copies part of the canvas into the framebuffer, turned. It goes block by block so that
// both sides stay in the processor's cache when the turn makes one of them jump rows.
static void copy_to_framebuffer(canvasrect_t const &rect)
{
    enum { BLOCK = 32 };

    for (int by = rect.y0; by < rect.y1; by += BLOCK)
    {
        for (int bx = rect.x0; bx < rect.x1; bx += BLOCK)
        {
            canvasrect_t const block = { bx, by, min(bx + BLOCK, rect.x1), min(by + BLOCK, rect.y1) };

            switch (panel.bpp)
            {
                case 8: copy_block<uint8_t>(block, 0x00, 0xff); break;
                case 16: copy_block<uint16_t>(block, 0x0000, 0xffff); break;
                default: copy_block<uint32_t>(block, 0xff000000u, 0xffffffffu); break;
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

// Makes the panel show the given part of the framebuffer. The details follow what
// KOReader and FBInk found the readers' own software to do.
static void refresh(canvasrect_t const &rect, bool const full)
{
    // the rectangle in the framebuffer's own coordinates
    vec2_t const a = canvas_to_fb(rect.x0, rect.y0);
    vec2_t const b = canvas_to_fb(rect.x1 - 1, rect.y1 - 1);

    int left   = min(a.x, b.x);
    int top    = min(a.y, b.y);
    int right  = max(a.x, b.x) + 1;
    int bottom = max(a.y, b.y) + 1;

    // hwtcon sometimes cuts a region a pixel short, so it gets a coarser grid.
    int const grid = panel.driver == DRIVER_HWTCON ? 16 : 1;

    left   = left / grid * grid;
    top    = top / grid * grid;
    right  = min((right + grid - 1) / grid * grid, panel.width);
    bottom = min((bottom + grid - 1) / grid * grid, panel.height);

    // Some kernels crash on degenerate regions.
    if (right - left <= 1 || bottom - top <= 1)
        return;

    einkrect_t const region = { (uint32_t)top, (uint32_t)left, (uint32_t)(right - left), (uint32_t)(bottom - top) };

    if (++panel.marker == 0)
        panel.marker = 1;

    uint32_t const waveform = full ? (uint32_t)WAVEFORM_GC16 : panel.waveform;
    uint32_t const mode     = full ? UPDATE_MODE_FULL : UPDATE_MODE_PARTIAL;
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

    if (g_einkLog)
        LOG_F(INFO, "E-ink: %s update %ux%u at %u,%u.", full ? "full" : "fast", region.width, region.height, region.left, region.top);
}

static void show(uint8_t const *frame, int const width, int const height)
{
    uint32_t const started = timerGetTicks();

    draw_picture(frame, width, height);
    einkTouchDraw(canvas_cur, panel.canvas.x, panel.canvas.y);

    uint32_t const drawn = timerGetTicks();

    canvasrect_t rect;
    bool const   changed = find_changes(&rect);

    if (full_refresh)
        rect = { 0, 0, panel.canvas.x, panel.canvas.y };
    else if (!changed)
        return;

    uint32_t const compared = timerGetTicks();

    copy_to_framebuffer(rect);

    uint32_t const copied = timerGetTicks();

    refresh(rect, full_refresh);

    for (int y = rect.y0; y < rect.y1; ++y)
    {
        size_t const at = (size_t)y * panel.canvas.x + rect.x0;
        memcpy(canvas_prev + at, canvas_cur + at, rect.x1 - rect.x0);
    }

    full_refresh = false;
    first_update = false;

    if (g_einkLog)
        LOG_F(INFO, "E-ink: frame took %u ms: %u to draw, %u to compare, %u to copy, %u to send.", timerGetTicks() - started,
              drawn - started, compared - drawn, copied - compared, timerGetTicks() - copied);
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
    copy_to_framebuffer(whole);
    refresh(whole, true);
    memcpy(canvas_prev, canvas_cur, bytes);

    // the next frame lays the picture out afresh, border and all
    picture      = {};
    full_refresh = true;

    einkTouchWait(60000);
}

void einkPresent(uint8_t const *frame, int32_t const width, int32_t const height)
{
    if (panel.driver == DRIVER_NONE || !frame || width <= 0 || height <= 0)
        return;

    // The panel is still busy with the last picture for a while after it was sent.
    // Sending more only queues them up, so wait here instead.
    if (!first_update)
    {
        uint32_t const since = timerGetTicks() - last_present;

        if (since < panel.interval)
            usleep((panel.interval - since) * 1000);
    }

    last_present = timerGetTicks();
    ++frame_count;
    show(frame, width, height);
}

#endif  // EDUKE32_EINK
