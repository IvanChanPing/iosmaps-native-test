package com.iosmaps.renderer.demo;

/** Purpose: allocate stable whole-word regions in a shared texture without moving live UVs.
 * Invocation: GL owner requests a region before its subimage upload.
 * Contract: one transparent texel border separates regions; null means use another page.
 * Verification: real word dimensions, boundary fits, nonoverlap and rejection checks.
 */
final class LabelAtlasLayout {
    final int side;
    private int x = 1, y = 1, row;
    LabelAtlasLayout(int side) { this.side = side; }
    int[] allocate(int width, int height) {
        if (width <= 0 || height <= 0 || width > side - 2 || height > side - 2) return null;
        int nx = x, ny = y, nr = row;
        if (nx + width + 1 > side) { nx = 1; ny += nr + 2; nr = 0; }
        if (ny + height + 1 > side) return null;
        x = nx + width + 2; y = ny; row = Math.max(nr, height);
        return new int[]{nx, ny};
    }
}
