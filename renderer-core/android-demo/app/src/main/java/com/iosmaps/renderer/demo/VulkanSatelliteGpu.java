package com.iosmaps.renderer.demo;

import java.nio.ByteBuffer;
import java.util.Arrays;

/** Purpose: the Vulkan half of the satellite raster pass (Build 2 Step 9 subset, 2026-12-10), so Satellite mode draws on the
 * Vulkan map instead of a blank grey screen. Name in the app: Satellite mode of the "Vulkan map" (TESTAPP_VK_MAP=1).
 * Invocation: VulkanMapPlanner on the Vulkan render worker, through SatelliteTiles.draw(scene, gpu) after mapFrame.
 * Contract: SatelliteTiles keeps every policy (fetch/decode, GPU budget + LRU, nearest-ancestor crop, stand-ins first); this
 * class only forwards texture create/delete and the frame's quad list to native VulkanSatellitePass. Texture ids are this
 * session's own counter (native rejects 0 and duplicates); native frees an image only after its last submit fence. A new
 * Vulkan session makes a new instance, so SatelliteTiles forgets the dead session's textures (owner change, no native call).
 * Clear: the planner passes the GLES grey (0xff515151) as the frame background; clear() here only starts the quad list.
 * Verification: native verify_vulkan_satellite (host llvmpipe vs the GLES program); Android via CI/phone (pending). */
final class VulkanSatelliteGpu implements SatelliteTiles.Gpu {
    private final VulkanClearSession session;
    private long nextId = 1;
    private long[] ids = new long[64];
    private float[] values = new float[64 * 7];   // x, y, span, u, v, du, dv per quad
    private int count;

    VulkanSatelliteGpu(VulkanClearSession session) { this.session = session; }

    @Override public void clear() { count = 0; }
    @Override public SatelliteTiles.Texture upload(TileKey key, int width, int height, ByteBuffer rgb5551, ByteBuffer rgba8) {
        long id = nextId++;
        return new SatelliteTiles.Texture(id, session.satUpload(id, width, height, rgb5551, rgba8));
    }
    @Override public void delete(SatelliteTiles.Texture texture) { session.satDelete(texture.handle); }
    @Override public void begin() {}
    @Override public void quad(SatelliteTiles.Texture texture, float x, float y, float span, float u, float v, float du, float dv) {
        if (count == ids.length) { ids = Arrays.copyOf(ids, count * 2); values = Arrays.copyOf(values, count * 2 * 7); }
        int o = count * 7;
        values[o] = x; values[o + 1] = y; values[o + 2] = span; values[o + 3] = u; values[o + 4] = v;
        values[o + 5] = du; values[o + 6] = dv;
        ids[count++] = texture.handle;
    }
    @Override public void end() { session.satFrame(Arrays.copyOf(ids, count), Arrays.copyOf(values, count * 7)); }
    // Native images die with the session (VulkanMapPass::shutdown); nothing Java-side to free.
    @Override public void dispose(boolean current) {}
}
