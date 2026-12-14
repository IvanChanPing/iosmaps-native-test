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
    /** Purpose: VectorKit point-caption wrapping (HorizontalTextLabelPart::breakLine 0x1b69c80b8 + mergeWordsToLines
     * 0x1b69c89fc). Words split at whitespace (flag bit8); a word starting with a "following" character (flag bit2 clear,
     * e.g. & - /) joins the previous word. Lines take words greedily while the span from the line's first word start
     * to the current word end stays <= limit, but a line shorter than 4 never breaks; then the smallest limit in
     * [3, limit-1] that keeps the same line count is used, which balances the lines.
     * Contract: units are UTF-16 characters (iOS counts glyphs; identical for unligated Latin text); neutral mode 0;
     * right-to-left paragraphs are left unwrapped here (iOS reverses word order first; not ported).
     * Verification: Actions TextContractTest fixtures from the iOS reference screenshot ("230 Fifth / Rooftop Bar"). */
    fun wrap(paragraph: String, limit: Int): List<String> {
        if(limit<=0||paragraph.length<=limit||java.text.Bidi.requiresBidi(paragraph.toCharArray(),0,paragraph.length)) return listOf(paragraph)
        val starts=ArrayList<Int>();val counts=ArrayList<Int>();var start=0;var count=0
        for(i in paragraph.indices) {
            if(flags(paragraph[i],null,0) and 8!=0) { starts.add(start);counts.add(count);start=i+1;count=0 } else ++count
        }
        if(count!=0) { starts.add(start);counts.add(count) }
        for(k in 1 until starts.size) if(counts[k]!=0&&flags(paragraph[starts[k]],null,0) and 2==0) {
            counts[k-1]=starts[k]+counts[k]-starts[k-1];counts[k]=0
        }
        val words=starts.indices.filter { counts[it]!=0 }.map { intArrayOf(starts[it],starts[it]+counts[it]) }
        if(words.isEmpty()) return listOf(paragraph)
        fun lines(max: Int): List<IntArray> {
            val out=ArrayList<IntArray>();var i=0
            while(i<words.size) {
                var end=words.size;var previous=0
                for(j in i until words.size) {
                    val length=words[j][1]-words[i][0]
                    if((previous>=4||previous==0)&&length>max) { end=j;break }
                    previous=length
                }
                val last=maxOf(i,end-1);out.add(intArrayOf(words[i][0],words[last][1]));i=last+1
            }
            return out
        }
        var best=lines(limit)
        if(best.size>1) { var low=3;var high=limit-1
            while(low<=high) { val mid=(low+high) ushr 1;val tried=lines(mid)
                if(tried.size<=best.size) { best=tried;high=mid-1 } else low=mid+1 } }
        return best.map { paragraph.substring(it[0],it[1]) }
    }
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
