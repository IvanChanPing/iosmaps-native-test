package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Purpose: the prebaked authentic iOS Flyover scene (Las Vegas, 8 decoded Apple style-98 tiles) shipped in
 * assets/flyover-scene, for the 3D button (Claude 2026-12-01).
 * Source: /tmp/iosmaps-claude/build_scene.py (nmt3325 geography.world_positions; local ENU metres, basis east/up/south).
 * Files: scene.txt = "origin lat lon", "bounds minE minU minS maxE maxU maxS", "mesh mesh.bin N" (N vertices x 20 bytes:
 * east, up, south, u, v float32), "splat splats.bin N" (N x 28 bytes: east, up, south, r, g, b, a), and one
 * "atlas atlas-i.rgba w h start count" per texture (raw RGBA8, w*h*4 bytes; mesh vertices [start, start+count)).
 * Contract: readHeader is tiny and runs on the UI thread; loadData reads ~15 MB and must run on a worker thread.
 * Every size is checked against scene.txt; a mismatch throws (shown in the status label, never drawn half-loaded).
 */
final class FlyoverAssets {
    static final String DIR = "flyover-scene";
    static final double EARTH = 40075016.686;
    double lat = Double.NaN, lon = Double.NaN;
    double minEast, maxEast, minSouth, maxSouth, ground;   // ground = lowest "up" value (metres), drawn at map level
    int meshVertices = -1, splatVertices = -1;
    final List<String> atlasNames = new ArrayList<>();
    int[] info;            // per atlas: width, height, start, count
    byte[] mesh, splats;
    byte[][] rgba;

    static FlyoverAssets readHeader(AssetManager assets) throws IOException {
        FlyoverAssets f = new FlyoverAssets();
        List<int[]> atlases = new ArrayList<>();
        try (BufferedReader in = new BufferedReader(new InputStreamReader(assets.open(DIR + "/scene.txt"), StandardCharsets.US_ASCII))) {
            for (String line; (line = in.readLine()) != null; ) {
                String[] p = line.trim().split("\\s+");
                switch (p[0]) {
                    case "origin": f.lat = Double.parseDouble(p[1]); f.lon = Double.parseDouble(p[2]); break;
                    case "bounds":
                        f.minEast = Double.parseDouble(p[1]); f.ground = Double.parseDouble(p[2]); f.minSouth = Double.parseDouble(p[3]);
                        f.maxEast = Double.parseDouble(p[4]); f.maxSouth = Double.parseDouble(p[6]); break;
                    case "mesh": f.meshVertices = Integer.parseInt(p[2]); break;
                    case "splat": f.splatVertices = Integer.parseInt(p[2]); break;
                    case "atlas":
                        f.atlasNames.add(p[1]);
                        atlases.add(new int[] {Integer.parseInt(p[2]), Integer.parseInt(p[3]), Integer.parseInt(p[4]), Integer.parseInt(p[5])});
                        break;
                    default: break;
                }
            }
        }
        if (Double.isNaN(f.lat) || f.meshVertices <= 0 || f.splatVertices < 0 || atlases.isEmpty())
            throw new IOException("flyover scene.txt incomplete");
        f.info = new int[atlases.size() * 4];
        for (int i = 0; i < atlases.size(); i++) System.arraycopy(atlases.get(i), 0, f.info, i * 4, 4);
        return f;
    }

    void loadData(AssetManager assets) throws IOException {
        byte[] m = read(assets, "mesh.bin", meshVertices * 20);
        byte[] s = read(assets, "splats.bin", splatVertices * 28);
        byte[][] tex = new byte[atlasNames.size()][];
        for (int i = 0; i < tex.length; i++) tex[i] = read(assets, atlasNames.get(i), info[i * 4] * info[i * 4 + 1] * 4);
        mesh = m; splats = s; rgba = tex;
    }

    private static byte[] read(AssetManager assets, String name, int expected) throws IOException {
        byte[] out = new byte[expected];
        try (InputStream in = assets.open(DIR + "/" + name)) {
            int done = 0;
            while (done < expected) {
                int n = in.read(out, done, expected - done);
                if (n < 0) break;
                done += n;
            }
            if (done != expected || in.read() != -1) throw new IOException("flyover " + name + " size mismatch (expected " + expected + ")");
        }
        return out;
    }

    // Scene origin in the map's z12 world units (4096 across the globe, y down) and ground metres per world unit.
    double worldX() { return (lon + 180.0) / 360.0 * 4096.0; }
    double worldY() {
        double r = Math.toRadians(lat);
        return (1 - Math.log(Math.tan(r) + 1 / Math.cos(r)) / Math.PI) / 2 * 4096.0;
    }
    double metresPerUnit() { return EARTH / 4096.0 * Math.cos(Math.toRadians(lat)); }
}
