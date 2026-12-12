package com.iosmaps.core

/** Purpose: use the published SF Pro optical tracking with the mapped Android system face.
 * Invocation: MapTextPlatform.shape on tile workers, before TextRunShaper; no density conversion here.
 * Contract: VectorKit24B156 FontTrackingCache uses lower integer buckets7..23 and their upper neighbour.
 * Apple HIG values are thousandths of em; Paint.letterSpacing is em. Shields use their own metrics.
 * Visual: spacing changes with source point size, independently of the shared glyph raster bucket.
 * Verification: Actions TextContractTest checks endpoints, interpolation and actual shaped advances.
 * Source: https://developer.apple.com/design/human-interface-guidelines/typography#Tracking-values
 * Table: https://developer.apple.com/design/human-interface-guidelines/typography.md (SF Pro). */
internal object SfProTracking {
    private val values = intArrayOf(34,26,19,12,6,0,-6,-11,-16,-20,-26,-25,-24,-23,-18,-12,-4,3)
    fun em(points: Float): Float {
        require(points.isFinite())
        val size=points.coerceIn(7f,24f)
        val lower=kotlin.math.floor(size).toInt().coerceAtMost(23)
        val fraction=size-lower
        return (values[lower-7]+(values[lower-6]-values[lower-7])*fraction)/1000f
    }
}
