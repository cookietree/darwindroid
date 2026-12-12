// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * A small JSON reader and writer for the OS library's manifests (OsManifest). Objects are LinkedHashMap (the keys keep their order),
 * arrays ArrayList, numbers Long or Double, then String, Boolean and null. Written here instead of using org.json so that the
 * manifest and verdict logic has no Android class in it and runs on a desktop JVM too (avf/app/test/OsLibraryTest.java).
 */
final class Json {
    private final String text;
    private int at;

    private Json(String text) {
        this.text = text;
    }

    /** The value TEXT holds; IllegalArgumentException says where it stops being JSON. */
    static Object parse(String text) {
        Json reader = new Json(text);
        Object value = reader.value(0);
        reader.space();
        if (reader.at != text.length()) throw reader.bad("text after the value");
        return value;
    }

    private IllegalArgumentException bad(String what) {
        return new IllegalArgumentException("JSON: " + what + " at character " + at);
    }

    private void space() {
        while (at < text.length() && " \t\r\n".indexOf(text.charAt(at)) >= 0) at++;
    }

    private Object value(int depth) {
        if (depth > 64) throw bad("nested too deep");   // a manifest is three levels; a file that is not one must not exhaust the stack
        space();
        if (at >= text.length()) throw bad("the end");
        char c = text.charAt(at);
        if (c == '{') {
            at++;
            Map<String, Object> object = new LinkedHashMap<>();
            space();
            if (peek('}')) return object;
            do {
                space();
                String key = string();
                space();
                expect(':');
                object.put(key, value(depth + 1));
                space();
            } while (peek(','));
            expect('}');
            return object;
        }
        if (c == '[') {
            at++;
            List<Object> array = new ArrayList<>();
            space();
            if (peek(']')) return array;
            do {
                array.add(value(depth + 1));
                space();
            } while (peek(','));
            expect(']');
            return array;
        }
        if (c == '"') return string();
        if (word("true")) return Boolean.TRUE;
        if (word("false")) return Boolean.FALSE;
        if (word("null")) return null;
        int start = at;
        while (at < text.length() && "+-0123456789.eE".indexOf(text.charAt(at)) >= 0) at++;
        String number = text.substring(start, at);
        try {
            if (number.matches("-?\\d{1,18}")) return Long.parseLong(number);
            if (!number.isEmpty()) return Double.parseDouble(number);
        } catch (NumberFormatException e) {
            // falls through
        }
        throw bad("no value");
    }

    private boolean peek(char c) {
        if (at < text.length() && text.charAt(at) == c) {
            at++;
            return true;
        }
        return false;
    }

    private void expect(char c) {
        if (!peek(c)) throw bad("no '" + c + "'");
    }

    private boolean word(String word) {
        if (!text.startsWith(word, at)) return false;
        at += word.length();
        return true;
    }

    private String string() {
        expect('"');
        StringBuilder s = new StringBuilder();
        while (at < text.length()) {
            char c = text.charAt(at++);
            if (c == '"') return s.toString();
            if (c != '\\') {
                s.append(c);
                continue;
            }
            if (at >= text.length()) break;
            c = text.charAt(at++);
            switch (c) {
                case 'n': s.append('\n'); break;
                case 't': s.append('\t'); break;
                case 'r': s.append('\r'); break;
                case 'b': s.append('\b'); break;
                case 'f': s.append('\f'); break;
                case 'u':
                    if (at + 4 > text.length()) throw bad("a short \\u escape");
                    try {
                        s.append((char) Integer.parseInt(text.substring(at, at + 4), 16));
                    } catch (NumberFormatException e) {
                        throw bad("a \\u escape that is not hexadecimal");
                    }
                    at += 4;
                    break;
                default: s.append(c);   // \" \\ \/
            }
        }
        throw bad("an unfinished string");
    }

    /** VALUE as indented JSON text, ending in a newline. */
    static String write(Object value) {
        StringBuilder s = new StringBuilder();
        write(s, value, "");
        return s.append('\n').toString();
    }

    private static void write(StringBuilder s, Object value, String indent) {
        if (value instanceof Map) {
            Map<?, ?> object = (Map<?, ?>) value;
            if (object.isEmpty()) {
                s.append("{}");
                return;
            }
            s.append("{\n");
            int n = 0;
            for (Map.Entry<?, ?> e : object.entrySet()) {
                s.append(indent).append(' ');
                quote(s, String.valueOf(e.getKey()));
                s.append(": ");
                write(s, e.getValue(), indent + " ");
                s.append(++n < object.size() ? ",\n" : "\n");
            }
            s.append(indent).append('}');
        } else if (value instanceof List) {
            List<?> array = (List<?>) value;
            s.append('[');
            for (int i = 0; i < array.size(); i++) {
                if (i > 0) s.append(", ");
                write(s, array.get(i), indent + " ");
            }
            s.append(']');
        } else if (value instanceof String) {
            quote(s, (String) value);
        } else {
            s.append(value);   // a number, a boolean or null
        }
    }

    private static void quote(StringBuilder s, String string) {
        s.append('"');
        for (int i = 0; i < string.length(); i++) {
            char c = string.charAt(i);
            if (c == '"' || c == '\\') s.append('\\').append(c);
            else if (c == '\n') s.append("\\n");
            else if (c < 0x20) s.append(String.format("\\u%04x", (int) c));
            else s.append(c);
        }
        s.append('"');
    }

    // ---- reading a parsed value without casts at every use: a missing or differently typed member is null ----

    @SuppressWarnings("unchecked")
    static Map<String, Object> object(Object value) {
        return value instanceof Map ? (Map<String, Object>) value : null;
    }

    static Map<String, Object> object(Map<String, Object> in, String key) {
        return in == null ? null : object(in.get(key));
    }

    @SuppressWarnings("unchecked")
    static List<Object> array(Map<String, Object> in, String key) {
        Object value = in == null ? null : in.get(key);
        return value instanceof List ? (List<Object>) value : new ArrayList<>();
    }

    static String string(Map<String, Object> in, String key) {
        Object value = in == null ? null : in.get(key);
        return value instanceof String ? (String) value : null;
    }

    /** The whole number at KEY, or -1. */
    static long number(Map<String, Object> in, String key) {
        Object value = in == null ? null : in.get(key);
        return value instanceof Long ? (Long) value : -1;
    }
}
