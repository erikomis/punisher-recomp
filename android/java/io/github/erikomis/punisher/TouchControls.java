package io.github.erikomis.punisher;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.hardware.input.InputManager;
import android.util.SparseArray;
import android.view.Choreographer;
import android.view.HapticFeedbackConstants;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.Map;

/**
 * On-screen controls for a third-person shooter, laid out the way mobile
 * shooters of this kind settled on (one thumb moves, the other aims and
 * fires):
 *
 *   left half      a floating stick: it appears wherever the thumb lands
 *                  and is the left stick (move)
 *   right half     drag anywhere to aim: finger speed becomes right-stick
 *                  deflection, so a flick turns fast and a slow drag aims
 *                  finely; it lets go the moment the finger stops
 *   FIRE (RT)      the big button under the right thumb; dragging while
 *                  holding it keeps aiming, so firing never stops the aim.
 *                  LT above it works the same way
 *   A B X Y        the face buttons in the Xbox's own colours and places,
 *                  so the game's on-screen prompts ("A continue") match;
 *                  sliding a finger across them moves the press
 *   WHT BLK        the white and black buttons, above them
 *   L3 R3, d-pad   small, out of the thumbs' way
 *   BACK START     top centre
 *   the eye        top right: hides the controls for a cutscene, and
 *                  brings them back
 *
 * They hide when a game controller is connected and come back when the
 * screen is touched. Settings, from env.txt in the app's files folder:
 *   PUNISHER_TOUCH=auto|1|0     auto (default): hidden while a pad is in
 *   PUNISHER_TOUCH_SCALE=1.0    size of everything
 *   PUNISHER_TOUCH_OPACITY=0.5  0.1 .. 1
 *   PUNISHER_TOUCH_LOOK=1.0     aim sensitivity
 *   PUNISHER_TOUCH_DEADZONE=0.22  the game's own stick dead zone, which a
 *                               small touch movement is lifted over
 *   PUNISHER_TOUCH_HAPTICS=1    a tick on each press
 *
 * The state goes to the game through nativeState() (game/src/host_touch.c),
 * merged with the real pad and the keyboard.
 */
public class TouchControls extends View
        implements Choreographer.FrameCallback, InputManager.InputDeviceListener {

    static native void nativeState(boolean shown, int digital, int analog,
                                   float lx, float ly, float rx, float ry);

    /* XBOX_GAMEPAD_* bits and bAnalogButtons[] slots (src/input/xinput_xbox.h). */
    static final int DPAD_UP = 0x01, DPAD_DOWN = 0x02, DPAD_LEFT = 0x04, DPAD_RIGHT = 0x08,
            START = 0x10, BACK = 0x20, LTHUMB = 0x40, RTHUMB = 0x80;
    static final int A = 0, B = 1, X = 2, Y = 3, BLACK = 4, WHITE = 5, LT = 6, RT = 7;

    /* Where a control is measured from. */
    static final int TL = 0, TR = 1, BL = 2, BR = 3, TC = 4;

    static final class Control {
        final String label;
        final int color, anchor, digital, analog, group;
        final float dx, dy, rdp;     /* centre from the anchor, radius, in dp */
        final boolean aims, pill;    /* dragging it aims; drawn as a pill */
        float x, y, r;               /* on screen, px */
        int presses;                 /* pointers holding it */

        Control(String label, int color, int anchor, float dx, float dy, float rdp,
                int digital, int analog, int group, boolean aims, boolean pill) {
            this.label = label; this.color = color; this.anchor = anchor;
            this.dx = dx; this.dy = dy; this.rdp = rdp;
            this.digital = digital; this.analog = analog; this.group = group;
            this.aims = aims; this.pill = pill;
        }
        boolean hit(float px, float py, float slack) {
            float rr = r * slack;
            if (pill)
                return Math.abs(px - x) < rr * 1.9f && Math.abs(py - y) < rr;
            float ex = px - x, ey = py - y;
            return ex * ex + ey * ey < rr * rr;
        }
    }

    static final int GROUP_NONE = 0, GROUP_FACE = 1, GROUP_DPAD = 2;
    static final int K_JOY = 1, K_LOOK = 2, K_BUTTON = 3, K_EYE = 4;

    static final class Pointer {
        int kind;
        Control control;
        float lastX, lastY;
    }

    private final ArrayList<Control> controls = new ArrayList<>();
    private final SparseArray<Pointer> pointers = new SparseArray<>();
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint ring = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rect = new RectF();
    private final float dp;

    /* Settings. */
    private final int mode;          /* 0 off, 1 always, 2 auto */
    private final float scale, opacity, lookGain, deadzone;
    private final boolean haptics;

    /* Floating stick. */
    private int joyPointer = -1;
    private float joyRestX, joyRestY, joyX, joyY, knobX, knobY, joyR;
    private float lx, ly;

    /* Aim: finger travel since the last frame, and the smoothed stick. */
    private float aimDx, aimDy, rx, ry;
    private long lastFrameNs;

    private boolean padConnected, touchedSincePad, userHidden;
    private float eyeX, eyeY, eyeR;
    private int sentDigital = -1, sentAnalog = -1;
    private float sentLx, sentLy, sentRx, sentRy;
    private boolean sentShown;

    public TouchControls(Context context, Map<String, String> env) {
        super(context);
        dp = context.getResources().getDisplayMetrics().density;
        String m = env.getOrDefault("PUNISHER_TOUCH", "auto");
        mode = m.equals("0") ? 0 : m.equals("1") ? 1 : 2;
        scale = clamp(parse(env, "PUNISHER_TOUCH_SCALE", 1f), 0.5f, 2f);
        opacity = clamp(parse(env, "PUNISHER_TOUCH_OPACITY", 0.5f), 0.1f, 1f);
        lookGain = clamp(parse(env, "PUNISHER_TOUCH_LOOK", 1f), 0.2f, 5f);
        deadzone = clamp(parse(env, "PUNISHER_TOUCH_DEADZONE", 0.22f), 0f, 0.6f);
        haptics = !"0".equals(env.get("PUNISHER_TOUCH_HAPTICS"));

        final int green = 0xFF43A047, red = 0xFFE53935, blue = 0xFF1E88E5,
                yellow = 0xFFFDD835, grey = 0xFF9E9E9E, white = 0xFFEEEEEE,
                black = 0xFF303030, fire = 0xFFD32F2F;
        /* Right thumb: the face diamond in the corner, FIRE beside it. */
        add("A", green, BR, 104, 58, 30, 0, A, GROUP_FACE, false, false);
        add("B", red, BR, 50, 112, 30, 0, B, GROUP_FACE, false, false);
        add("X", blue, BR, 158, 112, 30, 0, X, GROUP_FACE, false, false);
        add("Y", yellow, BR, 104, 166, 30, 0, Y, GROUP_FACE, false, false);
        add("FIRE", fire, BR, 268, 112, 54, 0, RT, GROUP_NONE, true, false);
        add("LT", grey, BR, 268, 246, 38, 0, LT, GROUP_NONE, true, false);
        add("WHT", white, BR, 56, 250, 24, 0, WHITE, GROUP_NONE, false, false);
        add("BLK", black, BR, 152, 250, 24, 0, BLACK, GROUP_NONE, false, false);
        add("R3", grey, BR, 370, 52, 24, RTHUMB, -1, GROUP_NONE, false, false);
        /* Left: L3 above where the stick rests; the d-pad top left. */
        add("L3", grey, BL, 48, 270, 24, LTHUMB, -1, GROUP_NONE, false, false);
        add("\u25B2", grey, TL, 110, 92, 24, DPAD_UP, -1, GROUP_DPAD, false, false);
        add("\u25BC", grey, TL, 110, 184, 24, DPAD_DOWN, -1, GROUP_DPAD, false, false);
        add("\u25C0", grey, TL, 64, 138, 24, DPAD_LEFT, -1, GROUP_DPAD, false, false);
        add("\u25B6", grey, TL, 156, 138, 24, DPAD_RIGHT, -1, GROUP_DPAD, false, false);
        /* Top centre. */
        add("BACK", grey, TC, -80, 34, 18, BACK, -1, GROUP_NONE, false, true);
        add("START", grey, TC, 80, 34, 18, START, -1, GROUP_NONE, false, true);

        text.setTextAlign(Paint.Align.CENTER);
        text.setFakeBoldText(true);
        ring.setStyle(Paint.Style.STROKE);

        InputManager im = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        if (im != null) {
            im.registerInputDeviceListener(this, null);
            padConnected = anyPad(im);
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    private void add(String label, int color, int anchor, float dx, float dy, float r,
                     int digital, int analog, int group, boolean aims, boolean pill) {
        controls.add(new Control(label, color, anchor, dx, dy, r, digital, analog,
                group, aims, pill));
    }

    private static float parse(Map<String, String> env, String k, float d) {
        try {
            String v = env.get(k);
            return v != null ? Float.parseFloat(v) : d;
        } catch (NumberFormatException e) {
            return d;
        }
    }

    private static float clamp(float v, float lo, float hi) {
        return v < lo ? lo : v > hi ? hi : v;
    }

    /* ── Layout ────────────────────────────────────────────────────── */

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        float u = dp * scale;
        for (Control c : controls) {
            c.r = c.rdp * u;
            switch (c.anchor) {
                case TL: c.x = c.dx * u;     c.y = c.dy * u;     break;
                case TR: c.x = w - c.dx * u; c.y = c.dy * u;     break;
                case BL: c.x = c.dx * u;     c.y = h - c.dy * u; break;
                case BR: c.x = w - c.dx * u; c.y = h - c.dy * u; break;
                default: c.x = w / 2f + c.dx * u; c.y = c.dy * u; break;
            }
        }
        joyR = 68 * u;
        joyRestX = 150 * u;
        joyRestY = h - 140 * u;
        eyeR = 20 * u;
        eyeX = w - 40 * u;
        eyeY = 34 * u;
    }

    /* ── Visibility ────────────────────────────────────────────────── */

    private boolean shown() {
        if (mode == 0 || userHidden)
            return false;
        return mode == 1 || !padConnected || touchedSincePad;
    }

    private static boolean anyPad(InputManager im) {
        for (int id : im.getInputDeviceIds()) {
            InputDevice d = im.getInputDevice(id);
            if (d == null || d.isVirtual())
                continue;
            int s = d.getSources();
            if ((s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
                return true;
        }
        return false;
    }

    private void refreshPads() {
        InputManager im = (InputManager) getContext().getSystemService(Context.INPUT_SERVICE);
        boolean was = padConnected;
        padConnected = im != null && anyPad(im);
        if (padConnected && !was)
            touchedSincePad = false;     /* a pad came in: step aside */
        invalidate();
    }

    @Override public void onInputDeviceAdded(int id) { refreshPads(); }
    @Override public void onInputDeviceRemoved(int id) { refreshPads(); }
    @Override public void onInputDeviceChanged(int id) { refreshPads(); }

    /* ── Touch ─────────────────────────────────────────────────────── */

    private Control controlAt(float x, float y, int group, float slack) {
        Control best = null;
        float bestD = Float.MAX_VALUE;
        for (Control c : controls) {
            if (group >= 0 && c.group != group)
                continue;
            if (!c.hit(x, y, slack))
                continue;
            float d = (x - c.x) * (x - c.x) + (y - c.y) * (y - c.y);
            if (d < bestD) { bestD = d; best = c; }
        }
        return best;
    }

    private void press(Control c) {
        if (c.presses++ == 0 && haptics)
            performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
    }

    private void down(int id, float x, float y) {
        Pointer p = new Pointer();
        p.lastX = x; p.lastY = y;
        float ex = x - eyeX, ey = y - eyeY;
        if (ex * ex + ey * ey < eyeR * eyeR * 2.5f) {
            p.kind = K_EYE;
        } else if (!shown()) {
            /* Hidden for a pad: a touch brings the controls back (and does
             * nothing else, so it cannot fire by surprise). */
            touchedSincePad = true;
            p.kind = 0;
        } else {
            Control c = controlAt(x, y, -1, 1.25f);
            if (c != null) {
                p.kind = K_BUTTON;
                p.control = c;
                press(c);
            } else if (x < getWidth() * 0.42f && joyPointer < 0) {
                p.kind = K_JOY;
                joyPointer = id;
                joyX = knobX = x;
                joyY = knobY = y;
                lx = ly = 0;
            } else {
                p.kind = K_LOOK;
            }
        }
        pointers.put(id, p);
    }

    private void move(int id, float x, float y) {
        Pointer p = pointers.get(id);
        if (p == null)
            return;
        float dx = x - p.lastX, dy = y - p.lastY;
        p.lastX = x; p.lastY = y;
        switch (p.kind) {
            case K_JOY: {
                float vx = x - joyX, vy = y - joyY;
                float len = (float) Math.hypot(vx, vy);
                if (len > joyR) {
                    /* Past the rim the stick follows the thumb, so a thumb
                     * that drifted keeps full control without lifting. */
                    float k = (len - joyR) / len;
                    joyX += vx * k; joyY += vy * k;
                    vx = x - joyX; vy = y - joyY;
                    len = joyR;
                }
                knobX = joyX + vx; knobY = joyY + vy;
                float mag = len / joyR;
                if (mag < 0.08f) {
                    lx = ly = 0;
                } else {
                    float out = deadzone + (1 - deadzone) * (mag - 0.08f) / 0.92f;
                    lx = vx / len * out;
                    ly = -vy / len * out;     /* screen y down, stick y up */
                }
                break;
            }
            case K_LOOK:
                aimDx += dx; aimDy += dy;
                break;
            case K_BUTTON:
                if (p.control.aims) {
                    aimDx += dx; aimDy += dy;
                } else if (p.control.group != GROUP_NONE
                        && !p.control.hit(x, y, 1.1f)) {
                    /* Slide across the face buttons (or the d-pad). */
                    Control n = controlAt(x, y, p.control.group, 1.1f);
                    if (n != null && n != p.control) {
                        p.control.presses--;
                        p.control = n;
                        press(n);
                    }
                }
                break;
            default:
                break;
        }
    }

    private void up(int id) {
        Pointer p = pointers.get(id);
        if (p == null)
            return;
        pointers.remove(id);
        if (p.kind == K_BUTTON) {
            p.control.presses--;
        } else if (p.kind == K_JOY) {
            joyPointer = -1;
            lx = ly = 0;
        } else if (p.kind == K_EYE) {
            userHidden = !userHidden;
            if (!userHidden)
                touchedSincePad = true;
        }
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        int i = e.getActionIndex();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
                down(e.getPointerId(i), e.getX(i), e.getY(i));
                break;
            case MotionEvent.ACTION_MOVE:
                for (int k = 0; k < e.getPointerCount(); k++)
                    move(e.getPointerId(k), e.getX(k), e.getY(k));
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                up(e.getPointerId(i));
                break;
            case MotionEvent.ACTION_CANCEL:
                while (pointers.size() > 0)
                    up(pointers.keyAt(0));
                break;
            default:
                break;
        }
        invalidate();
        return true;
    }

    /* ── Each frame: aim, then tell the game ───────────────────────── */

    @Override
    public void doFrame(long now) {
        float dt = lastFrameNs == 0 ? 1f / 60 : (now - lastFrameNs) / 1e9f;
        lastFrameNs = now;
        if (dt <= 0 || dt > 0.1f)
            dt = 1f / 60;

        /* Finger speed in dp/s -> deflection. Full at 1400 dp/s (a brisk
         * swipe) at sensitivity 1; a gentle curve below it, lifted over the
         * game's dead zone so the slowest drag still moves the view. */
        float tx = 0, ty = 0;
        float vx = aimDx / dp / dt, vy = aimDy / dp / dt;
        aimDx = aimDy = 0;
        float v = (float) Math.hypot(vx, vy);
        if (v > 8f) {
            float mag = (float) Math.pow(Math.min(1f, v * lookGain / 1400f), 0.7);
            float out = deadzone + (1 - deadzone) * mag;
            tx = vx / v * out;
            ty = -vy / v * out;
        }
        /* A little smoothing against touch jitter; a stopped finger lets go
         * within a couple of frames. */
        float k = Math.min(1f, dt * 30f);
        rx += (tx - rx) * k;
        ry += (ty - ry) * k;
        if (Math.abs(rx) < 0.02f && tx == 0) rx = 0;
        if (Math.abs(ry) < 0.02f && ty == 0) ry = 0;

        int digital = 0, analog = 0;
        boolean on = shown();
        if (on) {
            for (Control c : controls) {
                if (c.presses <= 0)
                    continue;
                digital |= c.digital;
                if (c.analog >= 0)
                    analog |= 1 << c.analog;
            }
        }
        float slx = on ? lx : 0, sly = on ? ly : 0, srx = on ? rx : 0, sry = on ? ry : 0;
        if (on != sentShown || digital != sentDigital || analog != sentAnalog
                || slx != sentLx || sly != sentLy || srx != sentRx || sry != sentRy) {
            try {
                nativeState(on, digital, analog, slx, sly, srx, sry);
            } catch (UnsatisfiedLinkError ignored) {
                /* libmain not loaded yet: the next frame tries again. */
                Choreographer.getInstance().postFrameCallback(this);
                return;
            }
            sentShown = on; sentDigital = digital; sentAnalog = analog;
            sentLx = slx; sentLy = sly; sentRx = srx; sentRy = sry;
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    /* ── Drawing ───────────────────────────────────────────────────── */

    private int alpha(float a) {
        return (int) (255 * clamp(a * opacity, 0f, 1f));
    }

    @Override
    protected void onDraw(Canvas cv) {
        float u = dp * scale;
        /* The eye is always there (dim), so the controls can come back. */
        ring.setStrokeWidth(2 * u);
        ring.setColor(Color.WHITE);
        ring.setAlpha(alpha(userHidden ? 0.9f : 0.6f));
        cv.drawCircle(eyeX, eyeY, eyeR, ring);
        fill.setColor(Color.WHITE);
        fill.setAlpha(alpha(userHidden ? 0.9f : 0.6f));
        cv.drawCircle(eyeX, eyeY, eyeR * (userHidden ? 0.25f : 0.45f), fill);
        if (!shown())
            return;

        /* The stick: where the thumb is, or faintly where it will be. */
        float bx = joyPointer >= 0 ? joyX : joyRestX, by = joyPointer >= 0 ? joyY : joyRestY;
        float kx = joyPointer >= 0 ? knobX : joyRestX, ky = joyPointer >= 0 ? knobY : joyRestY;
        fill.setColor(Color.BLACK);
        fill.setAlpha(alpha(0.35f));
        cv.drawCircle(bx, by, joyR, fill);
        ring.setColor(Color.WHITE);
        ring.setAlpha(alpha(joyPointer >= 0 ? 0.9f : 0.5f));
        cv.drawCircle(bx, by, joyR, ring);
        fill.setColor(Color.WHITE);
        fill.setAlpha(alpha(joyPointer >= 0 ? 0.85f : 0.45f));
        cv.drawCircle(kx, ky, joyR * 0.42f, fill);

        for (Control c : controls) {
            boolean on = c.presses > 0;
            fill.setColor(c.color);
            fill.setAlpha(alpha(on ? 0.95f : 0.45f));
            ring.setColor(on ? Color.WHITE : c.color);
            ring.setAlpha(alpha(on ? 1f : 0.85f));
            if (c.pill) {
                rect.set(c.x - c.r * 1.9f, c.y - c.r, c.x + c.r * 1.9f, c.y + c.r);
                cv.drawRoundRect(rect, c.r, c.r, fill);
                cv.drawRoundRect(rect, c.r, c.r, ring);
            } else {
                cv.drawCircle(c.x, c.y, c.r * (on ? 0.94f : 1f), fill);
                cv.drawCircle(c.x, c.y, c.r, ring);
            }
            if (c.analog == RT) {
                /* A crosshair on FIRE. */
                ring.setColor(Color.WHITE);
                ring.setAlpha(alpha(0.9f));
                cv.drawCircle(c.x, c.y, c.r * 0.38f, ring);
                cv.drawLine(c.x - c.r * 0.62f, c.y, c.x - c.r * 0.2f, c.y, ring);
                cv.drawLine(c.x + c.r * 0.2f, c.y, c.x + c.r * 0.62f, c.y, ring);
                cv.drawLine(c.x, c.y - c.r * 0.62f, c.x, c.y - c.r * 0.2f, ring);
                cv.drawLine(c.x, c.y + c.r * 0.2f, c.x, c.y + c.r * 0.62f, ring);
                continue;
            }
            boolean dark = c.color == 0xFFFDD835 || c.color == 0xFFEEEEEE;
            text.setColor(dark ? Color.BLACK : Color.WHITE);
            text.setAlpha(alpha(1f));
            text.setTextSize(c.label.length() > 2 ? c.r * 0.62f : c.r * 0.95f);
            cv.drawText(c.label, c.x, c.y - (text.descent() + text.ascent()) / 2, text);
        }
    }

    void release() {
        Choreographer.getInstance().removeFrameCallback(this);
        InputManager im = (InputManager) getContext().getSystemService(Context.INPUT_SERVICE);
        if (im != null)
            im.unregisterInputDeviceListener(this);
    }
}
