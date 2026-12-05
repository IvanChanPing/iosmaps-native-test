package com.iosmaps.renderer.demo;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Collections;
import javax.imageio.ImageIO;
import java.io.ByteArrayInputStream;

/** Purpose: reconcile all 19 real sample DvMt sheets and inspect native crosswalk texels.
 * Invocation: host JVM with exactly 19 captured material paths, no synthetic fixtures.
 * Contract: production typed resolver enforces EOF; prints raw normalized factors at
 * z16/z17 and checks crosswalk alpha26 transitions independently of key8 byte alpha.
 * Verification: parser/image data only; not an iOS framebuffer or Android UI test. */
public final class GroundMaterialHostTest {
    public static void main(String[] args) throws Exception {
        if (args.length != 19) throw new IllegalArgumentException("Exactly 19 real material files required");
        java.util.Set<Long> ids = new java.util.HashSet<>();
        for (String file : args) {
            byte[] data = Files.readAllBytes(Path.of(file));
            long id = java.nio.ByteBuffer.wrap(data).order(java.nio.ByteOrder.LITTLE_ENDIAN).getLong(8);
            if (!ids.add(id)) throw new AssertionError("Duplicate material identity");
            // Worker precomputes all integer zooms: check every selected image in
            // that range is decodable from the actual source, not only z16/z17.
            for (int z=0;z<=26;z++) {
                DaVinciMaterial m=DaVinciMaterial.decode(data,z,Collections.emptyMap());
                if(m.texture!=null && ImageIO.read(new ByteArrayInputStream(m.texture))==null)
                    throw new AssertionError("Undecodable selected native image at z"+z);
            }
            for (int z : new int[] {16, 17}) {
                DaVinciMaterial m = DaVinciMaterial.decode(data, z, Collections.emptyMap());
                System.out.printf("%016x z%d rgba=%.9f,%.9f,%.9f,%.9f textureBytes=%d%n", id, z,
                        m.factor[0], m.factor[1], m.factor[2], m.factor[3], m.texture == null ? 0 : m.texture.length);
            }
            if (id == 0x11020000000000fdL) {
                for (int z : new int[] {15, 16, 17}) {
                    float expected = z == 15 ? 0.21f : z == 16 ? 0.5f : 1f;
                    DaVinciMaterial m = DaVinciMaterial.decode(data, z, Collections.emptyMap());
                    if (Math.abs(m.factor[3] - expected) > 1e-7f) throw new AssertionError("Native alpha26");
                }
                DaVinciMaterial m = DaVinciMaterial.decode(data, 17, Collections.emptyMap());
                java.awt.image.BufferedImage image = ImageIO.read(new ByteArrayInputStream(m.texture));
                if (image.getWidth() != 60 || image.getHeight() != 32) throw new AssertionError("Native PNG dimensions");
                if ((image.getRGB(30, 8) >>> 24) != 0 || image.getRGB(30, 24) != 0xffffffff)
                    throw new AssertionError("Native PNG halves");
                System.out.printf("crosswalk texel (30,8)=%08x (30,24)=%08x%n", image.getRGB(30,8), image.getRGB(30,24));
            }
        }
        System.out.println("PASS 19 distinct materials / 38 zoom factors / exact EOF");
    }
}
