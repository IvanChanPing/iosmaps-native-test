package com.iosmaps.core

/** Purpose: retain the shipped TextDataStringInfo line-break facts without inventing a wrap width.
 * Invocation: PlatformGlyphs paragraph segmentation; the width-aware caption layout can consume flags.
 * Contract: bits1/2 mean permitted leading/following sides, bit4 non-ASCII adjacency in CJK modes,
 * bit8 exactly space or U+2000..U+200B. Modes0/1/2/3 are native neutral/simplified/Japanese/traditional.
 * Source: VectorKit24B156 generateLineBreakInfo0x1b68f7180 and its four getBreakingCharacterSets
 * initializers; exact UTF16 arrays read at0x1ec69c530..0x1ec69c740 in retained REA evidence.
 * Visual: U+001E preserves authored paragraph lines; automatic wrapping is a separate width policy.
 * Verification: Actions source whitespace/paragraph/punctuation assertions; no approximate ICU replacement. */
internal object SourceLineBreaks {
    private val simplifiedLeading = "\u0028\u300a\uff10\uff17\u005b\u300c\uff11\uff18\u007b\u300e\uff12\uff19\u2018\u3016\uff13\uff3b\u201c\u3010\uff14\uff5b\u3014\uff08\uff15\u3008\uff0e\uff16"
    private val simplifiedFollowing = "\u0021\u00b7\u201d\uff07\u0029\u02c9\u3015\uff09\u002c\u02c7\u3009\uff0c\u002e\u00a8\u300b\uff0e\u003a\u3003\u300d\uff1a\u003b\u3005\u300f\uff1b\u003f\u2014\u3017\uff1f\u005d\uff5e\u3011\uff3d\u007d\u2016\u2236\uff40\u3001\u2026\uff01\uff5c\u3002\u2019\uff02\uff5d"
    private val traditionalLeading = "\u0028\u005b\u007b\u00a3\u00a5\u0027\u0022\u2035\u3008\u300a\u300c\u300e\u3014\u301d\ufe34\ufe59\ufe5b\uff08\uff5b\ufe35\ufe37\ufe39\ufe3b\ufe3d\ufe3f\ufe41\ufe43\ufe4f"
    private val traditionalFollowing = "\u0021\u0029\u002c\u002e\u003a\u003b\u003f\u005d\u007d\u00a2\u00b7\u2013\u2014\u0020\u0027\u0022\u2022\u0020\u3001\u3002\u3006\u301e\u3015\u3009\u300b\u300d\ufe30\ufe31\ufe32\ufe33\ufe50\ufe51\ufe52\ufe53\ufe54\ufe55\ufe56\ufe58\ufe5a\ufe5c\uff01\uff09\uff0c\uff0e\uff1a\uff1b\uff1f\ufe36\ufe38\ufe3a\ufe3c\ufe3e\ufe40\ufe42\ufe57\uff3d\uff5c\uff5d\uff64"
    private val japaneseLeading = "\u0024\uff62\uff3b\u300e\u0028\u2018\uff5b\u3010\u005b\u201c\u3008\uffe5\u005c\uff08\u300a\uff04\u007b\u3014\u300c\uffe1"
    private val japaneseFollowing = "\u0021\uff70\u201d\u3049\u0025\uff9e\uff09\u3063\u0029\uff9f\u3015\u3083\u002c\u3001\uff3d\u3085\u002e\u3002\uff5d\u3087\u003f\uff0c\u3009\u308e\u005d\uff0e\u300b\u30a1\u007d\u30fb\u300d\u30a3\uff61\uff1a\u300f\u30a5\uff63\uff1b\u3011\u30a7\uff64\uff1f\u00b0\u30a9\uff65\uff01\u2032\u30c3\uff67\u309b\u2033\u30e3\uff68\u309c\u2103\u30e5\uff69\u30fd\uffe0\u30e7\uff6a\u30fe\uff05\u30ee\uff6b\u309d\u2030\u30f5\uff6c\u309e\u3041\u30f6\uff6d\u3005\u3043\uff6e\u30fc\u3045\uff6f\u2019\u3047"
    private val otherFollowing = "\u0026\u002d\u002f\u2010\u2013\u2014"
    fun paragraphs(text: String): List<String> = text.split('\u001e','\n')
    fun flags(character: Char, previous: Char?, mode: Int): Int {
        val leading=when(mode) { 1 -> simplifiedLeading; 2 -> japaneseLeading; 3 -> traditionalLeading; else -> "" }
        val following=when(mode) { 1 -> simplifiedFollowing; 2 -> japaneseFollowing; 3 -> traditionalFollowing; else -> otherFollowing }
        var bits=0
        if(character !in leading) bits=bits or 1
        if(character !in following) bits=bits or 2
        fun nonAscii(c: Char?) = c != null && c > '\u007e' && c != '\u007f'
        if(mode!=0 && (nonAscii(character)||nonAscii(previous))) bits=bits or 4
        if(character==' ' || character in '\u2000'..'\u200b') bits=bits or 8
        return bits
    }
}
