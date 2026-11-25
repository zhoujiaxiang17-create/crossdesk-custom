package cn.crossdesk.mobile;

import org.json.JSONArray;
import org.json.JSONObject;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/** Host-confirmed desktop modes. Requests are scoped to the native display identity. */
final class RemoteDisplayResolutions {
    static final long SWITCH_COOLDOWN_MS = 500L;

    static final class Mode {
        final int width, height;
        Mode(int width, int height) { this.width = width; this.height = height; }
        boolean same(Mode other) { return other != null && width == other.width && height == other.height; }
        String label() { return width + " × " + height; }
    }

    static final class Display {
        final int id;
        final String key;
        final Mode current;
        final boolean supportsCustomResolution;
        final List<Mode> modes = new ArrayList<>();

        Display(JSONObject value) throws Exception {
            id = (int) integer(value, "display_id", 0, 31);
            Object identity = value.get("display_key");
            if (!(identity instanceof String)) throw new IllegalArgumentException();
            key = (String) identity;
            if (key.isEmpty() || key.getBytes(StandardCharsets.UTF_8).length > 1024 || key.indexOf('\0') >= 0) {
                throw new IllegalArgumentException();
            }
            current = mode(value);
            supportsCustomResolution = value.optBoolean("supports_custom_resolution", false);
            JSONArray options = value.getJSONArray("modes");
            if (options.length() > 256) throw new IllegalArgumentException();
            for (int i = 0; i < options.length(); i++) {
                Mode item = mode(options.getJSONObject(i));
                if (!supports(item)) modes.add(item);
            }
        }

        boolean supports(Mode value) {
            for (Mode item : modes) if (item.same(value)) return true;
            return false;
        }
    }

    static final class Request {
        final int displayId;
        final String displayKey;
        final Mode mode;
        final long id;
        final boolean custom;

        Request(Display display, Mode mode, long id) {
            this(display, mode, id, false);
        }

        Request(Display display, Mode mode, long id, boolean custom) {
            this.displayId = display.id;
            this.displayKey = display.key;
            this.mode = mode;
            this.id = id;
            this.custom = custom;
        }

        boolean matches(JSONObject value) throws Exception {
            if (integer(value, "request_id", 1, 0xffffffffL) != id || !mode.same(mode(value))) {
                return false;
            }
            if (custom) return true;
            return integer(value, "display_id", 0, 31) == displayId &&
                    displayKey.equals(value.get("display_key"));
        }
    }

    private List<Display> displays = new ArrayList<>();
    private Mode localResolution;
    private long lastSwitchAtMs;
    Request requested;
    boolean pending, failed, coolingDown;

    void setLocalResolution(int width, int height) {
        int evenWidth = width & ~1;
        int evenHeight = height & ~1;
        if (evenWidth < 640 || evenHeight < 480 || evenWidth > 8192 || evenHeight > 8192) {
            localResolution = null;
            return;
        }
        localResolution = new Mode(evenWidth, evenHeight);
    }

    Mode localResolution() { return localResolution; }

    boolean isLocalResolution(Mode mode) {
        return localResolution != null && localResolution.same(mode);
    }

    List<Mode> optionsFor(Display display) {
        List<Mode> options = new ArrayList<>();
        if (display == null) return options;
        if (localResolution != null &&
                (display.supports(localResolution) || display.supportsCustomResolution)) {
            options.add(localResolution);
        }
        for (Mode item : display.modes) {
            if (localResolution == null || !localResolution.same(item)) {
                options.add(item);
            }
        }
        return options;
    }

    String optionLabel(Display display, Mode mode) {
        if (mode == null) return "";
        if (display != null && isLocalResolution(mode)) {
            String suffix = display.supportsCustomResolution
                    ? L10n.tr("本机 · 虚拟屏")
                    : L10n.tr("本机");
            return mode.label() + " (" + suffix + ")";
        }
        return mode.label();
    }

    Display display(int id) {
        for (Display display : displays) if (display.id == id) return display;
        return null;
    }

    Request begin(int displayId, Mode mode) {
        return begin(displayId, mode, System.currentTimeMillis());
    }

    Request begin(int displayId, Mode mode, long nowMs) {
        Display display = display(displayId);
        if (pending || display == null || mode == null) return null;
        boolean supported = display.supports(mode) ||
                (display.supportsCustomResolution && isLocalResolution(mode));
        if (!supported || display.current.same(mode)) return null;
        if (lastSwitchAtMs != 0 && nowMs >= lastSwitchAtMs &&
                nowMs - lastSwitchAtMs < SWITCH_COOLDOWN_MS) {
            coolingDown = true;
            return null;
        }
        long next = requested == null ? 1 : (requested.id + 1) & 0xffffffffL;
        boolean custom = isLocalResolution(mode) && display.supportsCustomResolution;
        requested = new Request(display, mode, next == 0 ? 1 : next, custom);
        pending = true;
        failed = false;
        coolingDown = false;
        lastSwitchAtMs = nowMs;
        return requested;
    }

    void expire(long id) {
        if (pending && requested != null && requested.id == id) {
            pending = false;
            failed = true;
            coolingDown = false;
        }
    }

    Request receive(JSONObject message) {
        try {
            int type = message.getInt("type");
            JSONArray values;
            JSONObject response = null;
            if (type == 3) {
                JSONObject host = message.getJSONObject("host_info");
                values = host.has("display_resolutions")
                        ? host.getJSONArray("display_resolutions")
                        : new JSONArray();
            } else if (type == 16) {
                response = message.getJSONObject("display_resolution");
                if (requested == null || !requested.matches(response) ||
                        !(response.get("accepted") instanceof Boolean)) {
                    return null;
                }
                values = message.getJSONArray("display_resolutions");
            } else {
                return null;
            }
            if (values.length() > 32) return null;
            List<Display> actual = new ArrayList<>();
            for (int i = 0; i < values.length(); i++) {
                Display display = new Display(values.getJSONObject(i));
                for (Display previous : actual) {
                    if (previous.id == display.id) return null;
                }
                actual.add(display);
            }
            displays = actual;
            coolingDown = false;
            if (response != null) {
                pending = false;
                boolean accepted = response.getBoolean("accepted");
                Display matched = display(requested.displayId);
                if (requested.custom) {
                    if (matched == null || !matched.current.same(requested.mode)) {
                        matched = null;
                        for (Display candidate : actual) {
                            if (candidate.current.same(requested.mode)) {
                                matched = candidate;
                                break;
                            }
                        }
                    }
                    failed = !accepted || matched == null;
                    if (!failed) {
                        return new Request(matched, requested.mode, requested.id, true);
                    }
                } else {
                    failed = !accepted || matched == null ||
                            !matched.key.equals(requested.displayKey) ||
                            !matched.current.same(requested.mode);
                    if (!failed) return requested;
                }
            } else if (pending) {
                Display display = display(requested.displayId);
                boolean stillValid = display != null &&
                        (requested.custom || display.key.equals(requested.displayKey)) &&
                        (display.supports(requested.mode) ||
                                (display.supportsCustomResolution &&
                                        isLocalResolution(requested.mode)));
                if (!stillValid) expire(requested.id);
            }
        } catch (Exception ignored) { /* Ignore malformed or unrelated control messages. */ }
        return null;
    }

    String feedback() {
        return pending ? L10n.tr("等待电脑端确认…")
                : coolingDown ? L10n.tr("切换过于频繁，请稍候再试。")
                : failed ? L10n.tr("调整失败，请重试。") : "";
    }

    private static Mode mode(JSONObject value) throws Exception {
        return new Mode((int) integer(value, "width", 1, 32768),
                (int) integer(value, "height", 1, 32768));
    }

    private static long integer(JSONObject value, String key, long min, long max) throws Exception {
        Object raw = value.get(key);
        if (!(raw instanceof Integer) && !(raw instanceof Long)) {
            throw new IllegalArgumentException();
        }
        long number = ((Number) raw).longValue();
        if (number < min || number > max) throw new IllegalArgumentException();
        return number;
    }
}
