/* Host gate for the terminal's deterministic natural-language file-view
 * parser (user/nl_read.h). The same header is compiled into INIT.ELF, so this
 * proves both the accepted phrasings and that ordinary sentences fall through
 * to the AI service instead of being mistaken for file paths. */
#include <stdio.h>
#include <string.h>
#include "nl_read.h"

static int failures = 0;

static void expect_parse(const char *input, int want, const char *want_path) {
    char out[64];
    out[0] = 0;
    int got = nl_read_parse(input, out, (int)sizeof(out));
    int ok = (got == want) && (!want || strcmp(out, want_path) == 0);
    printf("%s parse(%s) -> %d '%s'\n", ok ? "PASS" : "FAIL", input, got, out);
    if (!ok) failures++;
}

static void expect_candidate(const char *token, int idx, int want, const char *want_path) {
    char out[80];
    out[0] = 0;
    int got = nl_read_candidate(token, idx, out, (int)sizeof(out));
    int ok = (got == want) && (!want || strcmp(out, want_path) == 0);
    printf("%s candidate(%s, %d) -> %d '%s'\n", ok ? "PASS" : "FAIL", token, idx, got, out);
    if (!ok) failures++;
}

int main(void) {
    /* Accepted natural-language phrasings. */
    expect_parse("show me HELLO.PY", 1, "HELLO.PY");
    expect_parse("show /HOME/Desktop/HELLO.PY", 1, "/HOME/Desktop/HELLO.PY");
    expect_parse("What is in /HOME/Desktop/WELCOME.TXT?", 1, "/HOME/Desktop/WELCOME.TXT");
    expect_parse("what's inside /HOME/Docs/Notes.txt!", 1, "/HOME/Docs/Notes.txt");
    expect_parse("read the file /HOME/README.MD", 1, "/HOME/README.MD");
    expect_parse("please display my notes.txt.", 1, "notes.txt");
    expect_parse("Can you show me the contents of \"/HOME/A.TXT\"", 1, "/HOME/A.TXT");
    expect_parse("contents of /HOME/Desktop/HELLO.PY", 1, "/HOME/Desktop/HELLO.PY");
    expect_parse("open /HOME/Desktop/HELLO.PY", 1, "/HOME/Desktop/HELLO.PY");
    expect_parse("print out HELLO.PY", 1, "HELLO.PY");
    /* Conversational read requests naming the file without a slash. */
    expect_parse("show me whats there in that hello.py file", 1, "hello.py");
    expect_parse("show me what's in HELLO.PY", 1, "HELLO.PY");
    expect_parse("show me what is in HELLO.PY", 1, "HELLO.PY");
    expect_parse("what is in that HELLO.PY file?", 1, "HELLO.PY");
    expect_parse("what's there inside /HOME/Desktop/HELLO.PY", 1,
                 "/HOME/Desktop/HELLO.PY");

    /* Ordinary prose, URLs, directories, and POSIX cat must not be captured. */
    expect_parse("show me a joke", 0, "");
    expect_parse("read the news", 0, "");
    expect_parse("what is 2+2?", 0, "");
    expect_parse("tell me about /HOME/X", 0, "");
    expect_parse("cat /HOME/Desktop/HELLO.PY", 0, "");
    expect_parse("show https://example.com", 0, "");
    expect_parse("show /HOME/Desktop/", 0, "");
    expect_parse("show 2.0", 0, "");
    expect_parse("show me what is 2+2?", 0, "");
    expect_parse("what is in my head?", 0, "");
    expect_parse("", 0, "");

    /* Path expansion candidates. */
    expect_candidate("/HOME/X", 0, 1, "/HOME/X");
    expect_candidate("/HOME/X", 1, 0, "");
    expect_candidate("HELLO.PY", 0, 1, "/HOME/HELLO.PY");
    expect_candidate("HELLO.PY", 1, 1, "/HOME/Desktop/HELLO.PY");
    expect_candidate("HELLO.PY", 7, 1, "/HELLO.PY");
    expect_candidate("HELLO.PY", 8, 0, "");

    if (failures) {
        printf("FAIL: %d terminal NL read checks failed\n", failures);
        return 1;
    }
    printf("PASS: terminal NL read parser + path candidates verified\n");
    return 0;
}
