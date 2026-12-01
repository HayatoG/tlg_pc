/* C interface of the GPU library (gpu/): shadPS4's Liverpool/Vulkan video core,
 * GnmDriver, VideoOut and kernel event queues, adapted to the native loader. */
#ifndef TLGGPU_H
#define TLGGPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
} TlgGpuConfig;
/* Registers kernel event queues (needed with or without graphics). */
void tlggpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int tlggpu_init(const TlgGpuConfig *config);
/* Unless TLG_CACHE_FLUSH_ON_EXIT=0: waits at most two seconds for queued shader-cache writes
 * before window close or restart skips destructors (from SpartanPort, @maze1377). */
void tlggpu_flush_cache(void);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t tlggpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int tlggpu_handle_fault(void *ucontext, void *address);
/* TLG_WRITE_LOG=1: prints the logged GPU-side writes to guest memory near the fault. */
void tlggpu_dump_guest_writes(void *ucontext);
/* Keyboard text entry through the game window (IME dialog). begin returns 0 when
 * no window exists; poll returns 0 typing, 1 confirmed, 2 cancelled (UTF-8 text). */
int tlggpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int tlggpu_text_input_poll(char *out_utf8, uint64_t size);
/* The save dialogs (sceSaveDataDialog), drawn over the game. kind: 1 save, 2 load, 3 delete
 * (the dialog's dispType); 0 for the toast of a save the game made without a dialog. */
typedef struct TlgSaveEntry {
    const char *title, *subtitle, *detail; /* the game's text for the save (UTF-8) */
    const char *icon;                      /* PNG path drawn beside it, or NULL */
    int64_t mtime;                         /* when it was saved (0: unknown) */
    uint64_t bytes;                        /* size on disk (0: unknown) */
    int is_new;                            /* the "New save" row */
} TlgSaveEntry;
/* The list. begin: 0 when no window exists. poll: -1 while open, -2 cancelled, else the index. */
int tlggpu_save_list_begin(int kind, const TlgSaveEntry *entries, int count, int focus);
int tlggpu_save_list_poll(void);
/* A message the player answers. code: a system message type (1 no data ... 14 too large), 100 the
 * game's own text, 101 an error code (value). buttons: 0 OK, 1 yes/no, 3 OK/cancel, -1 the
 * code's own. entry: the save it is about, or NULL. begin: 0 when no window exists.
 * poll: -1 while open, 1 yes/OK, 2 no/cancel. */
int tlggpu_save_message_begin(int kind, int code, uint64_t value, const char *text, int buttons,
                              const TlgSaveEntry *entry);
int tlggpu_save_message_poll(void);
/* The game closed its dialog: the list or message goes away unanswered. */
void tlggpu_save_dialog_close(void);
/* "Saving..." panel: active 1 shows it (percent < 0: no bar; text NULL keeps the last), 0 hides
 * it; active 2 shows it briefly, for dialogs the port answers at once. */
void tlggpu_save_progress(int kind, int active, int percent, const char *text);
/* "Game saved" in the corner (repeats within a few seconds are dropped). */
void tlggpu_save_toast(int kind);
/* 1 while the in-game settings menu is open: the game's pad input is held neutral. */
int tlggpu_overlay_captures_input(void);
/* A short message at the top of the screen (any thread). */
void tlggpu_overlay_notice(const char *text, float seconds);
/* The mouse, gathered by the window thread while the game has it (SDL relative mode: the window
 * has focus, the port's menu is closed and Esc did not release it; a click takes it again).
 * take: motion in mouse counts and wheel notches since the last call, then cleared. Buttons are
 * bits (1 << (SDL button - 1)): held now, and pressed since the last call (a short click). */
typedef struct {
    float dx, dy;
    uint32_t held, pressed;
    int32_t wheel_up, wheel_down, wheel_left, wheel_right;
    int32_t captured;
} TlgGpuMouse;
void tlggpu_mouse_take(TlgGpuMouse *mouse);
/* Mouse and keyboard settings (tlg.ini; the menu changes the mouse ones live). key_map: the
 * tlg.ini key_map value, the TLG_KEY_MAP syntax (runtime_pad.c), read once at start. */
typedef struct {
    int32_t mouse_enabled, invert_y;
    float sensitivity, smoothing, accel, deadzone;
    char key_map[512];
} TlgGpuInputSettings;
void tlggpu_input_settings(TlgGpuInputSettings *settings);
/* Freeze report (src/runtime_freeze.c): the GPU library marks its blocking calls (event queue,
 * GPU idle and vblank waits, GPU thread commands, readbacks, page faults) through these hooks. */
typedef void (*TlgGpuWaitBegin)(const char *kind, const void *object, const char *name, uintptr_t frame);
typedef void (*TlgGpuWaitEnd)(void);
void tlggpu_set_wait_hooks(TlgGpuWaitBegin begin, TlgGpuWaitEnd end);
/* Flip requests from the game, flips handed to the presenter, presents done, vblank ticks,
 * page-protection faults being handled now and handled so far. */
typedef struct { uint64_t submitted, shown, presented, vblanks, faults_in_progress, faults_handled; } TlgGpuFrameCounters;
void tlggpu_frame_counters(TlgGpuFrameCounters *out);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned tlggpu_symbol_count(void);
#ifdef __cplusplus
}
#endif
#endif
