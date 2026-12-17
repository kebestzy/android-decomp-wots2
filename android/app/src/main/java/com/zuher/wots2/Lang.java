package com.zuher.wots2;

/** Beta 7: menu dua bahasa. 0=Indonesia (default), 1=English. */
final class Lang {
    private Lang() {}
    static boolean en(SettingsStore s) { return s != null && s.language == 1; }
    static String t(SettingsStore s, String id, String en) { return en(s) ? en : id; }
}
