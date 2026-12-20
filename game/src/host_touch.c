/*
 * The Android touch controls' way into the game: the overlay
 * (android/java/.../TouchControls.java) draws itself as an ordinary View
 * above SDL's surface and reports the pad it is showing through
 * nativeState(); the toolkit's input layer asks xbox_InputOverlayMerge()
 * for it on every poll of port 0 and adds it to the real pad and the
 * keyboard (src/input/xinput_device.c).
 *
 * The fields are separate atomics: a poll that sees a button from one
 * report and a stick from the next is harmless, as on a real pad.
 */
#include <jni.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include "xinput_xbox.h"

static atomic_int s_shown;       /* the overlay is on screen */
static atomic_int s_digital;     /* XBOX_GAMEPAD_* bits */
static atomic_int s_analog;      /* bit i: bAnalogButtons[i] pressed */
static atomic_int s_sticks[4];   /* LX, LY, RX, RY, -32767..32767, Y up */

JNIEXPORT void JNICALL
Java_io_github_erikomis_punisher_TouchControls_nativeState(
        JNIEnv *env, jclass cls, jboolean shown, jint digital, jint analog,
        jfloat lx, jfloat ly, jfloat rx, jfloat ry)
{
    const float v[4] = { lx, ly, rx, ry };
    (void)env; (void)cls;
    for (int i = 0; i < 4; i++) {
        float f = v[i] < -1.f ? -1.f : v[i] > 1.f ? 1.f : v[i];
        atomic_store(&s_sticks[i], (int)(f * 32767.f));
    }
    atomic_store(&s_digital, digital);
    atomic_store(&s_analog, analog);
    atomic_store(&s_shown, shown ? 1 : 0);
}

/* BACK and START both held on the overlay: the quit gesture
 * (host_controllers.c's punisher_quit_held times it). */
int punisher_touch_quit_chord(void);
int punisher_touch_quit_chord(void)
{
    const int both = XBOX_GAMEPAD_START | XBOX_GAMEPAD_BACK;
    return atomic_load(&s_shown) && (atomic_load(&s_digital) & both) == both;
}

static void merge_stick(SHORT *dst, int v)
{
    if (abs(v) > abs((int)*dst))
        *dst = (SHORT)v;
}

int xbox_InputOverlayMerge(XBOX_INPUT_STATE *s);
int xbox_InputOverlayMerge(XBOX_INPUT_STATE *s)
{
    int analog = atomic_load(&s_analog);

    if (!atomic_load(&s_shown))
        return 0;
    s->Gamepad.wButtons |= (WORD)atomic_load(&s_digital);
    for (int i = 0; i < 8; i++)
        if (analog & (1 << i))
            s->Gamepad.bAnalogButtons[i] = 255;
    merge_stick(&s->Gamepad.sThumbLX, atomic_load(&s_sticks[0]));
    merge_stick(&s->Gamepad.sThumbLY, atomic_load(&s_sticks[1]));
    merge_stick(&s->Gamepad.sThumbRX, atomic_load(&s_sticks[2]));
    merge_stick(&s->Gamepad.sThumbRY, atomic_load(&s_sticks[3]));
    return 1;
}
