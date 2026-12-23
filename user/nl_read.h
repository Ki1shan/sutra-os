/* user/nl_read.h — deterministic natural-language file-view parser.
 *
 * SUTRA's shell speaks natural language first: free text normally goes to the
 * ring-3 AI service. A local file view is a common, unambiguous request
 * ("show me HELLO.PY", "what is in /HOME/Desktop/WELCOME.TXT"), so the terminal
 * recognizes that narrow intent and reads the file straight from the VFS —
 * instantly and without inference. It is deliberately conservative: if the
 * line has no clear read verb + path-like token, it returns 0 and the line
 * still falls through to the AI service.
 *
 * Header-only so tests/host/test_terminal_nl_read.c compiles the exact same
 * logic on the host and proves ordinary sentences are never hijacked.
 */
#ifndef SUTRA_NL_READ_H
#define SUTRA_NL_READ_H

static char nl_read_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int nl_read_is_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static const char *nl_read_skip_spaces(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

/* Match one word at a word boundary; returns the pointer just past it or 0. */
static const char *nl_read_word(const char *s, const char *word) {
    const char *p = s;
    while (*word) {
        if (nl_read_lower(*p) != nl_read_lower(*word)) return 0;
        p++;
        word++;
    }
    if (nl_read_is_word_char(*p)) return 0;
    return p;
}

/* Match a space-separated phrase, case-insensitive, tolerating extra spaces. */
static const char *nl_read_phrase(const char *s, const char *phrase) {
    s = nl_read_skip_spaces(s);
    while (*phrase) {
        const char *w = phrase;
        while (*w && *w != ' ') {
            if (nl_read_lower(*s) != nl_read_lower(*w)) return 0;
            s++;
            w++;
        }
        if (nl_read_is_word_char(*s)) return 0;
        phrase = w;
        while (*phrase == ' ') phrase++;
        if (!*phrase) return s;
        if (*s != ' ' && *s != '\t') return 0;
        s = nl_read_skip_spaces(s);
    }
    return s;
}

/* Parse a natural-language file-view line.
 * On success fills `out` with the file token and returns 1; otherwise 0. */
static int nl_read_parse(const char *input, char *out, int cap) {
    if (!input || !out || cap < 2) return 0;
    const char *s = nl_read_skip_spaces(input);

    /* Optional polite prefixes (up to two, e.g. "please can you ..."). */
    for (int pass = 0; pass < 2; pass++) {
        const char *t = nl_read_word(s, "please");
        if (!t) t = nl_read_word(s, "pls");
        if (!t) t = nl_read_phrase(s, "can you");
        if (!t) t = nl_read_phrase(s, "could you");
        if (!t) t = nl_read_phrase(s, "would you");
        if (!t) t = nl_read_phrase(s, "will you");
        if (!t) break;
        s = nl_read_skip_spaces(t);
    }

    static const char *const verbs[] = {
        "what is inside", "what's inside", "whats inside",
        "what is in", "what's in", "whats in",
        "what is there inside", "what's there inside", "whats there inside",
        "what is there in", "what's there in", "whats there in",
        "show me the contents of", "show contents of", "contents of",
        "show me", "read me", "print out",
        "show", "read", "display", "view", "print", "open",
        0
    };
    const char *p = 0;
    for (int i = 0; verbs[i]; i++) {
        p = nl_read_phrase(s, verbs[i]);
        if (p) break;
    }
    if (!p) return 0;
    p = nl_read_skip_spaces(p);

    /* Optional filler words between the verb and the path. These cover the
     * natural ways a person asks: "show me what's in that hello.py file",
     * "show me whats there in that hello.py file", "what is in that file". */
    for (int i = 0; i < 9; i++) {
        const char *t = nl_read_phrase(p, "what is");
        if (!t) t = nl_read_phrase(p, "what's");
        if (!t) t = nl_read_phrase(p, "whats");
        if (!t) t = nl_read_phrase(p, "there");
        if (!t) t = nl_read_phrase(p, "that");
        if (!t) t = nl_read_phrase(p, "this");
        if (!t) t = nl_read_phrase(p, "the");
        if (!t) t = nl_read_phrase(p, "file");
        if (!t) t = nl_read_phrase(p, "contents");
        if (!t) t = nl_read_phrase(p, "content");
        if (!t) t = nl_read_phrase(p, "of");
        if (!t) t = nl_read_phrase(p, "inside");
        if (!t) t = nl_read_phrase(p, "in");
        if (!t) t = nl_read_phrase(p, "my");
        if (!t) t = nl_read_phrase(p, "a");
        if (!t) break;
        p = nl_read_skip_spaces(t);
    }

    /* Optional quote or parenthesis around the token. */
    char quote = 0;
    if (*p == '"' || *p == '\'') {
        quote = *p++;
    } else if (*p == '(') {
        quote = ')';
        p++;
    }

    int n = 0;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        if (quote && *p == quote) break;
        if (n >= cap - 1) return 0;  /* token too long for the caller's buffer */
        out[n++] = *p++;
    }
    out[n] = 0;

    /* Sentence punctuation at the end of an unquoted token is not part of it. */
    if (!quote) {
        while (n > 0) {
            char c = out[n - 1];
            if (c == '.' || c == ',' || c == ';' || c == ':' ||
                c == '!' || c == '?' || c == ')') {
                out[--n] = 0;
            } else {
                break;
            }
        }
    }

    if (n < 2) return 0;
    int has_slash = 0, has_dot = 0, has_alpha = 0;
    for (int i = 0; i < n; i++) {
        char c = out[i];
        if (c == '/') has_slash = 1;
        if (c == '.') has_dot = 1;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) has_alpha = 1;
        if (c == ':') return 0;  /* scheme/port: URL, not a file path */
    }
    if (out[n - 1] == '/') return 0;    /* a directory, not a file */
    if (!has_alpha) return 0;
    if (!has_slash && !has_dot) return 0;  /* bare prose word -> let AI answer */
    return 1;
}

#define NL_READ_MAX_PATHS 8

/* Expand relative file tokens over the real SUTRA home folders, then root.
 * Absolute tokens have exactly one candidate (index 0). Returns 1 if `idx`
 * names a candidate, 0 when the list is exhausted. */
static int nl_read_candidate(const char *token, int idx, char *out, int cap) {
    static const char *const rel_dirs[NL_READ_MAX_PATHS] = {
        "/HOME/", "/HOME/Desktop/", "/HOME/Documents/", "/HOME/Downloads/",
        "/HOME/Pictures/", "/HOME/Videos/", "/HOME/Music/", "/"
    };
    int n = 0;
    if (!token || !out || cap < 2 || idx < 0) return 0;
    if (token[0] == '/') {
        if (idx != 0) return 0;
        while (token[n] && n < cap - 1) {
            out[n] = token[n];
            n++;
        }
        out[n] = 0;
        return 1;
    }
    if (idx >= NL_READ_MAX_PATHS) return 0;
    const char *d = rel_dirs[idx];
    while (*d && n < cap - 1) out[n++] = *d++;
    const char *p = token;
    while (*p && n < cap - 1) out[n++] = *p++;
    out[n] = 0;
    return 1;
}

#endif /* SUTRA_NL_READ_H */
