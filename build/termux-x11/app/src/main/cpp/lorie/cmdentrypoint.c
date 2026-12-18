#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma ide diagnostic ignored "bugprone-reserved-identifier"
#pragma ide diagnostic ignored "OCUnusedMacroInspection"
#pragma ide diagnostic ignored "EndlessLoop"
#define __USE_GNU
#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/ioctl.h>
#include <libgen.h>
#include <globals.h>
#include <xkbsrv.h>
#include <errno.h>
#include <inpututils.h>
#include <randrstr.h>
#include <linux/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include "lorie.h"
#include <eventstr.h>
#include <mi.h>

#define log(prio, ...) __android_log_print(ANDROID_LOG_ ## prio, "LorieNative", __VA_ARGS__)

static int argc = 0;
static char** argv = NULL;
__LIBC_HIDDEN__ volatile int conn_fd = -1; // The only variable shared with activity code.
extern DeviceIntPtr lorieMouse, lorieTouch, lorieKeyboard, loriePen, lorieEraser;
extern ScreenPtr pScreenPtr;
extern int ucs2keysym(long ucs);
void lorieKeysymKeyboardEvent(KeySym keysym, int down);

char *xtrans_unix_path_x11 = NULL;
char *xtrans_unix_dir_x11 = NULL;

struct xorg_list registeredBuffers;

static void* startServer(__unused void* cookie) {
    char* envp[] = { NULL };
    exit(dix_main(argc, (char**) argv, envp));
}

static Bool detectTracer(void)
{
    FILE *fp;
    char  line[256];
    int pid = 0;

    fp = fopen("/proc/self/status", "r");
    if (!fp)
        return TRUE;

    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "TracerPid:", 10) == 0) {
            sscanf(line+10, "%d", &pid);
            break;
        }
    }

    if (pid != 0)
        log(INFO, "Tracer detected");

    fclose(fp);
    return pid != 0;
}

JNIEXPORT jboolean JNICALL
Java_io_breadstick_x11_CmdEntryPoint_start(JNIEnv *env, __unused jclass cls, jobjectArray args) {
    pthread_t t;
    JavaVM* vm = NULL;
    // execv's argv array is a bit incompatible with Java's String[], so we do some converting here...
    argc = (*env)->GetArrayLength(env, args) + 1; // Leading executable path
    argv = (char**) calloc(argc, sizeof(char*));

    argv[0] = (char*) "Xlorie";
    for(int i=1; i<argc; i++) {
        jstring js = (jstring)((*env)->GetObjectArrayElement(env, args, i - 1));
        const char *pjc = (*env)->GetStringUTFChars(env, js, JNI_FALSE);
        argv[i] = (char *) calloc(strlen(pjc) + 1, sizeof(char)); //Extra char for the terminating NULL
        strcpy((char *) argv[i], pjc);
        (*env)->ReleaseStringUTFChars(env, js, pjc);
    }

    {
        cpu_set_t mask;
        long num_cpus = sysconf(_SC_NPROCESSORS_ONLN);

        for (int i = num_cpus/2; i < num_cpus; i++)
            CPU_SET(i, &mask);

        if (sched_setaffinity(0, sizeof(cpu_set_t), &mask) == -1)
            log(ERROR, "Failed to set process affinity: %s", strerror(errno));
    }

    if (getenv("TERMUX_X11_DEBUG") && !fork()) {
        // Printing logs of local logcat.
        char pid[32] = {0};
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        sprintf(pid, "%d", getppid());
        execlp("logcat", "logcat", "--pid", pid, NULL);
    }

    // No matter what tracer is attached.
    // In the case of gdb or lldb LD_PRELOAD is already set.
    // In the case of proot or proot-distro libtermux-exec in LD_PRELOAD will break linking.
    if (access("/data/data/com.termux/files/usr/lib/libtermux-exec.so", F_OK) == 0 && !detectTracer()
            && !getenv("XSTARTUP_LD_PRELOAD"))
        setenv("LD_PRELOAD", "/data/data/com.termux/files/usr/lib/libtermux-exec.so", 1);

    // adb sets TMPDIR to /data/local/tmp which is pretty useless.
    if (!strcmp("/data/local/tmp", getenv("TMPDIR") ?: ""))
        unsetenv("TMPDIR");

    if (!getenv("TMPDIR")) {
        if (access("/tmp", F_OK) == 0)
            setenv("TMPDIR", "/tmp", 1);
        else if (access("/data/data/com.termux/files/usr/tmp", F_OK) == 0)
            setenv("TMPDIR", "/data/data/com.termux/files/usr/tmp", 1);
    }

    if (!getenv("TMPDIR")) {
        char* error = (char*) "$TMPDIR is not set. Normally it is pointing to /tmp of a container.";
        log(ERROR, "%s", error);
        dprintf(2, "%s\n", error);
        return JNI_FALSE;
    }

    {
        char* tmp = getenv("TMPDIR");
        char cwd[1024] = {0};

        if (!getcwd(cwd, sizeof(cwd)) || access(cwd, F_OK) != 0)
            chdir(tmp);
        asprintf(&xtrans_unix_path_x11, "%s/.X11-unix/X", tmp);
        asprintf(&xtrans_unix_dir_x11, "%s/.X11-unix/", tmp);
    }

    log(VERBOSE, "Using TMPDIR=\"%s\"", getenv("TMPDIR"));

    {
        const char *root_dir = dirname(getenv("TMPDIR"));
        const char* pathes[] = {
                "/etc/X11/fonts", "/usr/share/fonts/X11", "/share/fonts", NULL
        };
        for (int i=0; pathes[i]; i++) {
            char current_path[1024] = {0};
            snprintf(current_path, sizeof(current_path), "%s%s", root_dir, pathes[i]);
            if (access(current_path, F_OK) == 0) {
                char default_font_path[4096] = {0};
                snprintf(default_font_path, sizeof(default_font_path),
                         "%s/misc,%s/TTF,%s/OTF,%s/Type1,%s/100dpi,%s/75dpi",
                         current_path, current_path, current_path, current_path, current_path, current_path);
                defaultFontPath = strdup(default_font_path);
                break;
            }
        }
    }

    if (!getenv("XKB_CONFIG_ROOT")) {
        // chroot case
        const char *root_dir = dirname(getenv("TMPDIR"));
        char current_path[1024] = {0};
        snprintf(current_path, sizeof(current_path), "%s/usr/share/X11/xkb", root_dir);
        if (access(current_path, F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", current_path, 1);
    }

    if (!getenv("XKB_CONFIG_ROOT")) {
        // proot case
        if (access("/usr/share/xkeyboard-config-2", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/usr/share/xkeyboard-config-2", 1);
        else if (access("/usr/share/X11/xkb", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/usr/share/X11/xkb", 1);
        // Termux case
        else if (access("/data/data/com.termux/files/usr/share/xkeyboard-config-2", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/data/data/com.termux/files/usr/share/xkeyboard-config-2", 1);
        else if (access("/data/data/com.termux/files/usr/share/X11/xkb", F_OK) == 0)
            setenv("XKB_CONFIG_ROOT", "/data/data/com.termux/files/usr/share/X11/xkb", 1);
    }

    if (!getenv("XKB_CONFIG_ROOT")) {
        char* error = (char*) "$XKB_CONFIG_ROOT is not set. Normally it is pointing to /usr/share/X11/xkb of a container.";
        log(ERROR, "%s", error);
        dprintf(2, "%s\n", error);
        return JNI_FALSE;
    }

    XkbBaseDirectory = getenv("XKB_CONFIG_ROOT");
    if (access(XkbBaseDirectory, F_OK) != 0) {
        log(ERROR, "%s is unaccessible: %s\n", XkbBaseDirectory, strerror(errno));
        printf("%s is unaccessible: %s\n", XkbBaseDirectory, strerror(errno));
        return JNI_FALSE;
    }

    (*env)->GetJavaVM(env, &vm);

    AChoreographer *choreographer = AChoreographer_getInstance();
    // Trigger it first time
    AChoreographer_postFrameCallback(choreographer, (AChoreographer_frameCallback) lorieChoreographerFrameCallback, choreographer);

    xorg_list_init(&registeredBuffers);
    pthread_create(&t, NULL, startServer, vm);
    return JNI_TRUE;
}

static Bool sendConfigureNotify(__unused ClientPtr pClient, void *closure) {
    // This must be done only on X server thread.
    lorieEvent* e = closure;
    __android_log_print(ANDROID_LOG_ERROR, "tx11-request", "window changed: %d %d %s", e->screenSize.width, e->screenSize.height, e->screenSize.name);
    lorieConfigureNotify(e->screenSize.width, e->screenSize.height, e->screenSize.framerate, e->screenSize.name_size, e->screenSize.name);
    free(e);
    return TRUE;
}

static Bool handleClipboardAnnounce(__unused ClientPtr pClient, __unused void *closure) {
    // This must be done only on X server thread.
    lorieHandleClipboardAnnounce();
    return TRUE;
}

static Bool handleClipboardData(__unused ClientPtr pClient, void *closure) {
    // This must be done only on X server thread.
    lorieHandleClipboardData(closure);
    return TRUE;
}

static Bool handleTouchEvent(__unused ClientPtr pClient, void *closure) {
    ValuatorMask mask;
    lorieEvent *e = closure;
    double x = max(min((float) e->touch.x, pScreenPtr->width), 0);
    double y = max(min((float) e->touch.y, pScreenPtr->height), 0);
    valuator_mask_zero(&mask);
    DDXTouchPointInfoPtr touch = TouchFindByDDXID(lorieTouch, e->touch.id, FALSE);

    // Avoid duplicating events
    if (touch && touch->active) {
        double oldx = 0, oldy = 0;
        if (e->touch.type == XI_TouchUpdate &&
            valuator_mask_fetch_double(touch->valuators, 0, &oldx) &&
            valuator_mask_fetch_double(touch->valuators, 1, &oldy) &&
            oldx == x && oldy == y)
            goto end;
    }

    // Sometimes activity part does not send XI_TouchBegin and sends only XI_TouchUpdate.
    if (e->touch.type == XI_TouchUpdate && (!touch || !touch->active))
        e->touch.type = XI_TouchBegin;

    if (e->touch.type == XI_TouchEnd && (!touch || !touch->active))
        goto end;

    valuator_mask_set_double(&mask, 0, x * 0xFFFF / (float) pScreenPtr->width);
    valuator_mask_set_double(&mask, 1, y * 0xFFFF / (float) pScreenPtr->height);
    QueueTouchEvents(lorieTouch, e->touch.type, e->touch.id, 0, &mask);

    end:
    free(e);
    return TRUE;
}

// Window commands run on the main loop, later than the input that follows them would: the main
// loop delivers queued input before it runs its work queue, so a click sent right after "raise this
// window" reached whichever window was on top before the raise. While a command is waiting, the
// pointer and keyboard events behind it wait in the same queue, in order; once it has run, input
// goes straight through again. Counted on the input thread, uncounted on the main loop.
static volatile int lorieOrderPending = 0;

void lorieInputOrderQueued(void) {
    __atomic_add_fetch(&lorieOrderPending, 1, __ATOMIC_SEQ_CST);
}

void lorieInputOrderDone(void) {
    __atomic_sub_fetch(&lorieOrderPending, 1, __ATOMIC_SEQ_CST);
}

static void lorieApplyInputEvent(lorieEvent *ev);

static Bool lorieDeferredInput(__unused ClientPtr pClient, void *closure) {
    lorieEvent *ev = closure;
    // The input thread queues events holding this lock; from the main loop it must be taken.
    input_lock();
    lorieApplyInputEvent(ev);
    input_unlock();
    lorieInputOrderDone();
    free(ev);
    return TRUE;
}
/*
 * Android hands Breadstick absolute pointer positions, which go into X with POINTER_NORAW: an absolute
 * position read as a raw (relative-device) value would be a jump of thousands of pixels. But programs
 * that read the mouse as motion read ONLY raw events (XI2 RawMotion): Wine's DirectInput and raw
 * input, SDL's relative mode, Chromium's pointer lock. Fable's cursor never moved (XPS Googlebook,
 * 2026-10-20). So each absolute move also queues a raw motion carrying how far it moved.
 */
static void lorieQueueRawDelta(DeviceIntPtr dev, double x, double y) {
    static double lastX, lastY;
    static Bool haveLast;
    double dx = x - lastX, dy = y - lastY;
    Bool had = haveLast;
    lastX = x; lastY = y; haveLast = TRUE;
    if (!had || (dx == 0 && dy == 0) || !dev)
        return;
    InternalEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.raw_event.header = ET_Internal;
    ev.raw_event.length = sizeof(RawDeviceEvent);
    ev.raw_event.type = ET_RawMotion;
    ev.raw_event.time = GetTimeInMillis();
    ev.raw_event.deviceid = dev->id;
    ev.raw_event.sourceid = dev->id;
    SetBit(ev.raw_event.valuators.mask, 0);
    SetBit(ev.raw_event.valuators.mask, 1);
    ev.raw_event.valuators.data[0] = ev.raw_event.valuators.data_raw[0] = dx;
    ev.raw_event.valuators.data[1] = ev.raw_event.valuators.data_raw[1] = dy;
    mieqEnqueue(dev, &ev);
}


void handleLorieEvents(int fd, __unused int ready, __unused void *ignored) {
    lorieEvent e = {0};

    if (ready & X_NOTIFY_ERROR) {
        LorieBuffer* buf;
        InputThreadUnregisterDev(fd);
        close(fd);
        // Only the connection in use takes the server's state with it. Each LorieView the app makes
        // opens a new one, and the hangup of the one before can be seen after the new one was added
        // (addFd runs on the main loop, this on the input thread): it used to mark the NEW
        // connection as gone, and nothing was sent to the app after that.
        // Checked and cleared in one step: between a plain check and the store, addFd (main loop)
        // could put the new connection in, and the store then marked that one as gone.
        if (!__sync_bool_compare_and_swap(&conn_fd, fd, -1))
            return;
        lorieEnableClipboardSync(FALSE);
        while ((buf = LorieBufferList_first(&registeredBuffers)))
            LorieBuffer_removeFromList(buf);
        return;
    }

    again:
    if (read(fd, &e, sizeof(e)) == sizeof(e)) {
        switch(e.type) {
            case EVENT_SCREEN_SIZE: {
                lorieEvent *copy = calloc(1, sizeof(lorieEvent) + e.screenSize.name_size + 1);
                memcpy(copy, &e, sizeof(e));
                copy->screenSize.name = copy->screenSize.name_size ? (char*) (copy + 1) : NULL;
                if (copy->screenSize.name_size)
                    read(fd, copy->screenSize.name, copy->screenSize.name_size);
                QueueWorkProc(sendConfigureNotify, NULL, copy);
                lorieWakeServer();
                break;
            }
            case EVENT_TOUCH: {
                lorieEvent *copy = calloc(1, sizeof(lorieEvent));
                memcpy(copy, &e, sizeof(e));
                QueueWorkProc(handleTouchEvent, NULL, copy);
                lorieWakeServer();
                break;
            }
            case EVENT_STYLUS_ENABLE: {
                lorieSetStylusEnabled(e.stylusEnable.enable);
                break;
            }
            case EVENT_STYLUS:
            case EVENT_MOUSE:
            case EVENT_KEY:
            case EVENT_UNICODE:
                if (__atomic_load_n(&lorieOrderPending, __ATOMIC_SEQ_CST) > 0) {
                    lorieEvent *copy = calloc(1, sizeof(lorieEvent));
                    if (copy) {
                        memcpy(copy, &e, sizeof(e));
                        lorieInputOrderQueued();
                        QueueWorkProc(lorieDeferredInput, NULL, copy);
                        lorieWakeServer();
                        break;
                    }
                }
                lorieApplyInputEvent(&e);
                break;
            case EVENT_CLIPBOARD_ENABLE:
                lorieEnableClipboardSync(e.clipboardEnable.enable);
                break;
            case EVENT_CLIPBOARD_ANNOUNCE:
                QueueWorkProc(handleClipboardAnnounce, NULL, NULL);
                lorieWakeServer();
                break;
            case EVENT_CLIPBOARD_SEND: {
                // The payload follows its event on the connection the event came from, which is not
                // always conn_fd: a connection being replaced stays registered until its hangup.
                char *data = calloc(1, e.clipboardSend.count + 1);
                if (!data)
                    break;
                if (read(fd, data, e.clipboardSend.count) < 0)
                    data[0] = 0;
                data[e.clipboardSend.count] = 0;
                QueueWorkProc(handleClipboardData, NULL, data);
                lorieWakeServer();
                break;
            }
            case EVENT_WINDOW_COMMAND: {
                // This is the input thread, where the window tree must not be touched: the move, the
                // raise or the focus is done by the main loop, between requests, as a client's would be.
                // Before this the app ran xdotool in a proot for each one, two or three processes
                // against Android's limit for every focus change.
                lorieEvent *copy = calloc(1, sizeof(lorieEvent));
                if (copy) {
                    memcpy(copy, &e, sizeof(e));
                    lorieInputOrderQueued(); // lorieWindowCommand counts it done
                    QueueWorkProc(lorieWindowCommand, NULL, copy);
                    lorieWakeServer();
                }
                break;
            }
        }

        int n;
        if (ioctl(fd, FIONREAD, &n) >= 0 && n > sizeof(e))
            goto again;
    }
}

// A pointer, stylus or keyboard event from the app, delivered: on the input thread, or from the
// main loop when it had to wait behind a window command (lorieDeferredInput).
static void lorieApplyInputEvent(lorieEvent *ev) {
    ValuatorMask mask;
    valuator_mask_zero(&mask);
    switch (ev->type) {
            case EVENT_STYLUS: {
                static int buttons_prev = 0;
                uint32_t released, pressed, diff;
                DeviceIntPtr device = ev->stylus.mouse ? lorieMouse : (ev->stylus.eraser ? lorieEraser : loriePen);
                if (!device) {
                    __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "got stylus event but device is not requested\n");
                    break;
                }
                __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "got stylus event %f %f %d %d %d %d %s\n", ev->stylus.x, ev->stylus.y, ev->stylus.pressure, ev->stylus.tilt_x, ev->stylus.tilt_y, ev->stylus.orientation,
                                    device == lorieMouse ? "lorieMouse" : (device == loriePen ? "loriePen" : "lorieEraser"));

                valuator_mask_set_double(&mask, 0, max(min(ev->stylus.x, pScreenPtr->width), 0));
                valuator_mask_set_double(&mask, 1, max(min(ev->stylus.y, pScreenPtr->height), 0));
                if (device != lorieMouse) {
                    valuator_mask_set_double(&mask, 2, ev->stylus.pressure);
                    valuator_mask_set_double(&mask, 3, ev->stylus.tilt_x);
                    valuator_mask_set_double(&mask, 4, ev->stylus.tilt_y);
                    valuator_mask_set_double(&mask, 5, ev->stylus.orientation);
                }
                QueuePointerEvents(device, MotionNotify, 0, POINTER_ABSOLUTE | POINTER_DESKTOP | (device == lorieMouse ? POINTER_NORAW : 0), &mask);

                diff = buttons_prev ^ ev->stylus.buttons;
                released = diff & ~ev->stylus.buttons;
                pressed = diff & ev->stylus.buttons;

                for (int i=0; i<3; i++) {
                    if (released & 0x1) {
                        QueuePointerEvents(device, ButtonRelease, i + 1, POINTER_RELATIVE, NULL);
                        __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "sending %d press", i+1);
                    }
                    if (pressed & 0x1) {
                        QueuePointerEvents(device, ButtonPress, i + 1, POINTER_RELATIVE, NULL);
                        __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "sending %d release", i+1);
                    }
                    released >>= 1;
                    pressed >>= 1;
                }
                buttons_prev = ev->stylus.buttons;

                break;
            }
            case EVENT_MOUSE: {
                int flags;
                switch(ev->mouse.detail) {
                    case 0: // BUTTON_UNDEFINED
                        flags = (ev->mouse.relative) ? POINTER_RELATIVE | POINTER_ACCELERATE : POINTER_ABSOLUTE | POINTER_SCREEN | POINTER_NORAW;
                        if (!ev->mouse.relative) {
                            ev->mouse.x = max(0, min(ev->mouse.x, pScreenPtr->width));
                            ev->mouse.y = max(0, min(ev->mouse.y, pScreenPtr->height));
                        }
                        valuator_mask_set_double(&mask, 0, (double) ev->mouse.x);
                        valuator_mask_set_double(&mask, 1, (double) ev->mouse.y);
                        QueuePointerEvents(lorieMouse, MotionNotify, 0, flags, &mask);
                        if (!ev->mouse.relative)
                            lorieQueueRawDelta(lorieMouse, ev->mouse.x, ev->mouse.y);
                        break;
                    case 1: // BUTTON_LEFT
                    case 2: // BUTTON_MIDDLE
                    case 3: // BUTTON_RIGHT
                        QueuePointerEvents(lorieMouse, ev->mouse.down ? ButtonPress : ButtonRelease, ev->mouse.detail, POINTER_RELATIVE, NULL);
                        break;
                    case 4: // BUTTON_SCROLL
                        if (ev->mouse.x) {
                            valuator_mask_zero(&mask);
                            valuator_mask_set_double(&mask, 2, (double) ev->mouse.x / 120);
                            QueuePointerEvents(lorieMouse, MotionNotify, 0, POINTER_RELATIVE, &mask);
                        }
                        if (ev->mouse.y) {
                            valuator_mask_zero(&mask);
                            valuator_mask_set_double(&mask, 3, (double) ev->mouse.y / 120);
                            QueuePointerEvents(lorieMouse, MotionNotify, 0, POINTER_RELATIVE, &mask);
                        }
                        break;
                }
                break;
            }
            case EVENT_KEY:
                QueueKeyboardEvents(lorieKeyboard, ev->key.state ? KeyPress : KeyRelease, ev->key.key);
                break;
            case EVENT_UNICODE: {
                int ks = ucs2keysym((long) ev->unicode.code);
                __android_log_print(ANDROID_LOG_DEBUG, "LorieNative", "Trying to input keysym %d\n", ks);
                lorieKeysymKeyboardEvent(ks, TRUE);
                lorieKeysymKeyboardEvent(ks, FALSE);
                break;
            }
        default:
            break;
    }
}

void lorieSendClipboardData(const char* data) {
    if (data && conn_fd != -1) {
        size_t len = strlen(data);
        lorieEvent e = { .clipboardSend = { .t = EVENT_CLIPBOARD_SEND, .count = len } };
        write(conn_fd, &e, sizeof(e));
        write(conn_fd, data, len);
    }
}

// Whether the app was asked: FALSE with no app connection, when no answer can come.
Bool lorieRequestClipboard(void) {
    if (conn_fd != -1) {
        lorieEvent e = { .type = EVENT_CLIPBOARD_REQUEST };
        return write(conn_fd, &e, sizeof(e)) == sizeof(e);
    }
    return FALSE;
}

// Breadstick rootless: tell the activity about a top-level window's geometry / mapped state.
void lorieSendWindowState(uint32_t window, int16_t x, int16_t y, uint16_t width, uint16_t height, uint8_t mapped, uint8_t popup, uint64_t buffer, const char *title, int32_t pid, const char *wmClass,
                          uint16_t minW, uint16_t minH, uint16_t maxW, uint16_t maxH, uint32_t transientFor, uint8_t kind,
                          uint8_t flags, const uint16_t *frame) {
    if (conn_fd != -1) {
        lorieEvent e = { .windowState = { .t = EVENT_WINDOW_STATE, .window = window,
                                          .x = x, .y = y, .width = width, .height = height, .mapped = mapped, .popup = popup, .buffer = buffer,
                                          .pid = pid, .minW = minW, .minH = minH, .maxW = maxW, .maxH = maxH,
                                          .transientFor = transientFor, .kind = kind, .flags = flags } };
        if (frame)
            memcpy(e.windowState.frame, frame, sizeof(e.windowState.frame));
        if (title)
            strncpy(e.windowState.title, title, sizeof(e.windowState.title) - 1);
        if (wmClass)
            strncpy(e.windowState.wmClass, wmClass, sizeof(e.windowState.wmClass) - 1);
        write(conn_fd, &e, sizeof(e));
    }
}

// Breadstick rootless: window [window] drew something since the last frame. Sent from the frame
// clock, once a frame at most, so the app redraws a window only when it changed.
void lorieSendWindowDamage(uint32_t window) {
    if (conn_fd != -1) {
        lorieEvent e = { .windowDamage = { .t = EVENT_WINDOW_DAMAGE, .window = window } };
        write(conn_fd, &e, sizeof(e));
    }
}

// Breadstick rootless: window [window] shows buffer [buffer] now (a Present flip made another
// pixmap the window's). Geometry as in the last EVENT_WINDOW_STATE; sent from the frame clock.
void lorieSendWindowBuffer(uint32_t window, uint64_t buffer, int16_t x, int16_t y, uint16_t width, uint16_t height) {
    if (conn_fd != -1) {
        lorieEvent e = { .windowBuffer = { .t = EVENT_WINDOW_BUFFER, .window = window, .x = x, .y = y,
                                           .width = width, .height = height, .buffer = buffer } };
        write(conn_fd, &e, sizeof(e));
    }
}

// Breadstick rootless: a client asked the window manager for something (LORIE_REQUEST_*). There is
// no X window manager here; the app is the window manager, so the request goes to it.
void lorieSendWindowRequest(uint32_t window, uint8_t request, int32_t a, int32_t b, int32_t c, int32_t d) {
    if (conn_fd != -1) {
        lorieEvent e = { .windowRequest = { .t = EVENT_WINDOW_REQUEST, .request = request, .window = window,
                                            .a = a, .b = b, .c = c, .d = d } };
        write(conn_fd, &e, sizeof(e));
    }
}

bool lorieConnectionAlive(void) {
    if (conn_fd == -1)
        return false;

    // Check if socket is closed or has errors.
    struct pollfd p = { .fd = conn_fd, .events = POLLIN | POLLHUP | POLLERR | POLLRDHUP };
    return !(poll(&p, 1, 0) == 1 && (p.revents & (POLLERR | POLLNVAL | POLLRDHUP | POLLHUP)));
}

static Bool addFd(__unused ClientPtr pClient, void *closure) {
    int fd = (int) (int64_t) closure;
    if (conn_fd != -1 && conn_fd != fd) {
        // The connection before this one has not been seen to hang up yet (handleLorieEvents will
        // close it when it does, and leaves this one alone): what was sent to it was not sent to
        // the new one, so the buffers are sent again and the clipboard waits for the app's word.
        LorieBuffer* buf;
        lorieEnableClipboardSync(FALSE);
        while ((buf = LorieBufferList_first(&registeredBuffers)))
            LorieBuffer_removeFromList(buf);
    }
    InputThreadRegisterDev(fd, handleLorieEvents, NULL);
    conn_fd = fd;
    lorieActivityConnected();
    return TRUE;
}

void lorieSendSharedServerState(int memfd) {
    if (conn_fd != -1) {
        lorieEvent e = { .type = EVENT_SHARED_SERVER_STATE };
        write(conn_fd, &e, sizeof(e));
        ancil_send_fd(conn_fd, memfd);
    }
}

void lorieRegisterBuffer(LorieBuffer* buffer) {
    unsigned long id = LorieBuffer_description(buffer)->id;
    if (conn_fd == -1 || LorieBufferList_findById(&registeredBuffers, id))
        return; // Already registered

    if (conn_fd != -1 && buffer) {
        lorieEvent e = { .type = EVENT_ADD_BUFFER };
        write(conn_fd, &e, sizeof(e));
        LorieBuffer_sendHandleToUnixSocket(buffer, conn_fd);
        LorieBuffer_addToList(buffer, &registeredBuffers);
        const LorieBuffer_Desc* desc = LorieBuffer_description(buffer);
        log(INFO, "Sent shared buffer width %d stride %d height %d format %d type %d id %llu", desc->width, desc->stride, desc->height, desc->format, desc->type, desc->id);
    }
}

void lorieUnregisterBuffer(LorieBuffer* buffer) {
    unsigned long id;
    if (!buffer || (!LorieBufferList_findById(&registeredBuffers, (id = LorieBuffer_description(buffer)->id))))
        return;  // Not exist or not registered so no need to unregister

    if (conn_fd != -1 && buffer) {
        lorieEvent e = { .removeBuffer = { .t = EVENT_REMOVE_BUFFER, .id = id } };
        write(conn_fd, &e, sizeof(e));
        LorieBuffer_removeFromList(buffer);
    }
}

/*
 * The keyboard focus moved: tell the app which top-level window has it now, whoever moved it. The
 * app keeps the window it last focused so a press on an open menu does not raise its parent over it;
 * a program that takes the focus itself (Steam's web helper does) left that stale, and pressing the
 * window the app thought was focused did nothing: no typing into a Floating terminal while Steam ran
 * (XPS Googlebook, 2026-10-20).
 */
/*
 * A pointer grab started or stopped confining the pointer to a window (Wine does it for a game's
 * ClipCursor). The app answers with Android pointer capture: while confined, the focused window takes
 * the mouse or touchpad as relative motion, which is what a game reading DirectInput expects;
 * absolute positions fought Wine re-centering the pointer and the cursor went all over the place
 * (Fable, XPS Googlebook, 2026-10-20).
 */
void DDXNotifyPointerConfine(DeviceIntPtr mouse, Bool confined) {
    static int last = -1;
    if (conn_fd == -1 || (int) confined == last)
        return;
    last = confined ? 1 : 0;
    lorieEvent e = { .pointerConfine = { .t = EVENT_POINTER_CONFINE, .confined = confined ? 1 : 0 } };
    write(conn_fd, &e, sizeof(e));
}

void DDXNotifyFocusChanged(DeviceIntPtr pDev, WindowPtr to) {
    if (conn_fd == -1)
        return;
    lorieEvent e = { .focusChanged = { .t = EVENT_WINDOW_FOCUS_CHANGED } };
    if (pDev && IsKeyboardDevice(pDev)) {
        e.focusChanged.known = 1;
        // None, PointerRoot and FollowKeyboard are small constants, not windows.
        if ((uintptr_t) to > 3) {
            WindowPtr w = to;
            while (w->parent && w->parent->parent)
                w = w->parent;
            if (w->parent)
                e.focusChanged.window = (uint32_t) w->drawable.id;
            // A menu holding the keyboard is not a window with the focus. GTK grabs the keyboard for a
            // menu it opens, and a grab sends focus events like a real move. Told of it, the app took
            // the menu for the focused window, so the press on a menu item first raised the program's
            // window over the menu, and the click landed behind it: Paste in the terminal's right-click
            // menu and LibreOffice's toolbar menus did nothing in Floating (app 3.0 to 4.0.0).
            if (w->parent && w->overrideRedirect)
                e.focusChanged.known = 0;
        }
    }
    write(conn_fd, &e, sizeof(e));
}

JNIEXPORT jobject JNICALL
Java_io_breadstick_x11_CmdEntryPoint_getXConnection(JNIEnv *env, __unused jobject cls) {
    int client[2];
    jclass ParcelFileDescriptorClass = (*env)->FindClass(env, "android/os/ParcelFileDescriptor");
    jmethodID adoptFd = (*env)->GetStaticMethodID(env, ParcelFileDescriptorClass, "adoptFd", "(I)Landroid/os/ParcelFileDescriptor;");
    socketpair(AF_UNIX, SOCK_STREAM, 0, client);
    QueueWorkProc(addFd, NULL, (void*) (int64_t) client[1]);
    lorieWakeServer();

    return (*env)->CallStaticObjectMethod(env, ParcelFileDescriptorClass, adoptFd, client[0]);
}

void* logcatThread(void *arg) {
    char buffer[4096];
    size_t len;
    while((len = read((int) (int64_t) arg, buffer, 4096)) >=0)
        write(2, buffer, len);
    close((int) (int64_t) arg);
    return NULL;
}

JNIEXPORT jobject JNICALL
Java_io_breadstick_x11_CmdEntryPoint_getLogcatOutput(JNIEnv *env, __unused jobject cls) {
    jclass ParcelFileDescriptorClass = (*env)->FindClass(env, "android/os/ParcelFileDescriptor");
    jmethodID adoptFd = (*env)->GetStaticMethodID(env, ParcelFileDescriptorClass, "adoptFd", "(I)Landroid/os/ParcelFileDescriptor;");
    const char *debug = getenv("TERMUX_X11_DEBUG");
    if (debug && !strcmp(debug, "1")) {
        pthread_t t;
        int p[2];
        pipe(p);
        fchmod(p[1], 0777);
        pthread_create(&t, NULL, logcatThread, (void*) (uint64_t) p[0]);
        return (*env)->CallStaticObjectMethod(env, ParcelFileDescriptorClass, adoptFd, p[1]);
    }
    return NULL;
}

JNIEXPORT jboolean JNICALL
Java_io_breadstick_x11_CmdEntryPoint_connected(__unused JNIEnv *env, __unused jclass clazz) {
    return conn_fd != -1;
}

JNIEXPORT void JNICALL
Java_io_breadstick_x11_CmdEntryPoint_listenForConnections(JNIEnv *env, jobject thiz) {
    int server_fd, client, count;
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr = { .s_addr = INADDR_ANY }, .sin_port = htons(PORT) };
    int addrlen = sizeof(address);
    jmethodID sendBroadcast = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, thiz), "sendBroadcast", "()V");
    uint8_t buffer[512] = {0};

    // Even in the case if it will fail for some reason everything will work fine
    // But connection will be delayed a bit

    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) == 0) {
        log(ERROR, "Socket creation failed: %s", strerror(errno));
        return;
    }

    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int));
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &(int){1}, sizeof(int));

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        log(ERROR, "Socket bind failed: %s", strerror(errno));
        close(server_fd);
        return;
    }

    if (listen(server_fd, 5) < 0) {
        log(ERROR, "Socket listen failed: %s", strerror(errno));
        close(server_fd);
        return;
    }

    while(1) {
        if ((client = accept(server_fd, (struct sockaddr *)&address, (socklen_t *)&addrlen)) < 0) {
            log(ERROR, "Socket accept failed: %s", strerror(errno));
            continue;
        }

        if ((count = read(client, buffer, sizeof(buffer))) > 0) {
            if (!memcmp(buffer, MAGIC, min(count, sizeof(MAGIC)))) {
                log(DEBUG, "New client connection!\n");
                (*env)->CallVoidMethod(env, thiz, sendBroadcast);
            }
        }
        close(client);
    }
}

void abort(void) {
    _exit(134);
}

void exit(int code) {
    _exit(code);
}
