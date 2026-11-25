package cn.crossdesk.mobile;

import org.json.JSONArray;
import org.json.JSONObject;
import org.junit.Test;
import java.util.List;
import static org.junit.Assert.*;

public class RemoteDisplayResolutionsTest {
    private static JSONObject hostInfoMessage(
            int displayId, String displayKey, int currentW, int currentH,
            int[][] modes, boolean supportsCustom) throws Exception {
        JSONArray modeList = new JSONArray();
        for (int[] m : modes) {
            modeList.put(new JSONObject().put("width", m[0]).put("height", m[1]));
        }
        JSONObject display = new JSONObject()
                .put("display_id", displayId)
                .put("display_key", displayKey)
                .put("width", currentW)
                .put("height", currentH)
                .put("supports_custom_resolution", supportsCustom)
                .put("modes", modeList);
        JSONObject hostInfo = new JSONObject()
                .put("display_resolutions", new JSONArray().put(display));
        return new JSONObject().put("type", 3).put("host_info", hostInfo);
    }

    @Test
    public void localResolutionAutoInjectedWithVirtualLabelAndEvenAligned() throws Exception {
        RemoteDisplayResolutions state = new RemoteDisplayResolutions();
        state.setLocalResolution(3097, 2065);
        assertNotNull(state.localResolution());
        assertEquals(3096, state.localResolution().width);
        assertEquals(2064, state.localResolution().height);

        state.receive(hostInfoMessage(0, "\\\\.\\DISPLAY1", 1920, 1080,
                new int[][]{{1920, 1080}, {1280, 720}}, true));

        RemoteDisplayResolutions.Display display = state.display(0);
        assertNotNull(display);
        assertTrue(display.supportsCustomResolution);

        List<RemoteDisplayResolutions.Mode> options = state.optionsFor(display);
        assertEquals(3, options.size());
        assertEquals(3096, options.get(0).width);
        assertEquals(2064, options.get(0).height);

        String customLabel = state.optionLabel(display, options.get(0));
        assertTrue(customLabel.contains("3096 × 2064"));
        assertTrue(customLabel.contains("本机 · 虚拟屏"));
        assertEquals("1920 × 1080", state.optionLabel(display, options.get(1)));
    }

    @Test
    public void customRequestAcceptsDisplayKeyTransitionOnVirtualDisplay() throws Exception {
        RemoteDisplayResolutions state = new RemoteDisplayResolutions();
        state.setLocalResolution(3096, 2064);
        state.receive(hostInfoMessage(0, "\\\\.\\DISPLAY1", 1920, 1080,
                new int[][]{{3096, 2064}, {1920, 1080}}, true));

        RemoteDisplayResolutions.Request request = state.begin(
                0, new RemoteDisplayResolutions.Mode(3096, 2064), 1000L);
        assertNotNull(request);
        assertTrue(request.custom);
        assertTrue(state.pending);

        JSONObject status = new JSONObject()
                .put("type", 16)
                .put("display_resolution", new JSONObject()
                        .put("display_id", request.displayId)
                        .put("display_key", request.displayKey)
                        .put("width", 3096)
                        .put("height", 2064)
                        .put("request_id", request.id)
                        .put("accepted", true)
                        .put("custom", true))
                .put("display_resolutions", new JSONArray().put(
                        new JSONObject()
                                .put("display_id", 0)
                                .put("display_key", "\\\\.\\DISPLAY2")
                                .put("width", 3096)
                                .put("height", 2064)
                                .put("supports_custom_resolution", true)
                                .put("modes", new JSONArray()
                                        .put(new JSONObject().put("width", 3096).put("height", 2064))
                                        .put(new JSONObject().put("width", 1920).put("height", 1080)))));

        RemoteDisplayResolutions.Request confirmed = state.receive(status);
        assertNotNull(confirmed);
        assertFalse(state.pending);
        assertFalse(state.failed);
        assertEquals("\\\\.\\DISPLAY2", confirmed.displayKey);
        assertEquals(3096, state.display(0).current.width);
        assertEquals(2064, state.display(0).current.height);
    }

    @Test
    public void cooldownAndPendingRejectRapidSwitches() throws Exception {
        RemoteDisplayResolutions state = new RemoteDisplayResolutions();
        state.receive(hostInfoMessage(0, "\\\\.\\DISPLAY1", 1920, 1080,
                new int[][]{{1920, 1080}, {1600, 900}, {1280, 720}}, false));

        RemoteDisplayResolutions.Request first = state.begin(
                0, new RemoteDisplayResolutions.Mode(1600, 900), 1000L);
        assertNotNull(first);
        assertTrue(state.pending);

        assertNull(state.begin(0, new RemoteDisplayResolutions.Mode(1280, 720), 1100L));

        state.expire(first.id);
        assertFalse(state.pending);
        assertTrue(state.failed);

        assertNull(state.begin(0, new RemoteDisplayResolutions.Mode(1280, 720), 1200L));
        assertTrue(state.coolingDown);

        RemoteDisplayResolutions.Request afterCooldown = state.begin(
                0, new RemoteDisplayResolutions.Mode(1280, 720), 1600L);
        assertNotNull(afterCooldown);
        assertFalse(state.coolingDown);
        assertTrue(state.pending);
    }

    @Test
    public void nativeDisplayUsesLocalLabelWhenCustomUnsupported() throws Exception {
        RemoteDisplayResolutions state = new RemoteDisplayResolutions();
        state.setLocalResolution(3096, 2064);
        state.receive(hostInfoMessage(0, "\\\\.\\DISPLAY1", 1920, 1080,
                new int[][]{{1920, 1080}, {3096, 2064}}, false));

        RemoteDisplayResolutions.Display display = state.display(0);
        List<RemoteDisplayResolutions.Mode> options = state.optionsFor(display);
        assertEquals(2, options.size());
        assertEquals(3096, options.get(0).width);
        assertEquals(2064, options.get(0).height);

        String label = state.optionLabel(display, options.get(0));
        assertTrue(label.contains("本机"));
        assertFalse(label.contains("虚拟屏"));

        RemoteDisplayResolutions.Request request = state.begin(0, options.get(0), 2000L);
        assertNotNull(request);
        assertFalse(request.custom);
    }
}
