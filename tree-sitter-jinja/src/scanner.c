#include <string.h>
#include "tree_sitter/alloc.h"
#include "tree_sitter/parser.h"

enum TokenType {
    TOKEN_TYPE_RAW_START,
    TOKEN_TYPE_RAW_CHAR,
    TOKEN_TYPE_RAW_END,
    TOKEN_INLINE_WORDS,
    TOKEN_TYPE_CONTENT,
};

typedef struct TokenStack {
    char ch[1024];
    int32_t pos;
} TokenStack;

static inline TokenStack token_stack_new() {
    TokenStack a;
    memset(&a, 0, sizeof(a));
    return a;
}

static inline bool token_stack_empty(TokenStack *const self) {
    return self->pos == 0;
}

static inline bool token_stack_push(TokenStack *const self, char ch) {
    if(self->pos == 1024) {
        return false;
    }

    self->ch[self->pos++] = ch;

    return true;
}

static inline bool token_stack_pop(TokenStack *const self) {
    if(self->pos == 0) {
        return false;
    }

    self->pos -= 1;

    return true;
}

static inline char token_stack_top(TokenStack *const self) {
    if(self->pos == 0) {
        return -1;
    }

    return self->ch[self->pos - 1];
}

static inline bool skip_white_space(TSLexer *lexer, bool skip_newline);
static inline bool is_white_space(int32_t ch);
static inline bool is_newline(int32_t ch);
static inline bool is_identifier_char(int32_t ch);
// After consuming '# ', returns true if the lookahead starts with an inline
// statement keyword ('# for', '# if', ...) followed by a word boundary.
// Consumes input in both cases; only call when prepared to treat the
// consumed text as content on false.
static inline bool match_inline_keyword(TSLexer *lexer);
static inline bool parse_sequence_impl(TSLexer *lexer, char const *sequence, uintptr_t len);
#define parse_sequence(lexer, sequence) parse_sequence_impl(lexer, sequence, sizeof(sequence) - 1)

typedef struct Scanner {
    /// is {% raw %}
    bool is_block_raw;
} Scanner;

static inline void skip_char(TSLexer *lexer, char ch);
#define is_matching_raw valid_symbols[TOKEN_TYPE_RAW_END]

// Try to match {% raw %} starting AFTER already consuming "{%".
// Returns true if matched, false otherwise.
static inline bool try_match_raw_block(TSLexer *lexer) {
    skip_char(lexer, '-');
    skip_white_space(lexer, true);
    if(parse_sequence(lexer, "raw")) {
        skip_white_space(lexer, true);
        skip_char(lexer, '-');
        if(parse_sequence(lexer, "%}")) {
            return true;
        }
    }
    return false;
}

bool tree_sitter_jinja_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    if(lexer->eof(lexer)) {
        return false;
    }
    Scanner *s = (Scanner *)payload;

    if(valid_symbols[TOKEN_INLINE_WORDS]) {
        lexer->result_symbol = TOKEN_INLINE_WORDS;
        TokenStack s = token_stack_new();
        while(true) {
            if(lexer->eof(lexer)) {
                return true;
            }
            if(is_newline(lexer->lookahead)) {
                if(token_stack_empty(&s)) {
                    break;
                }
            }
            switch(lexer->lookahead) {
                case '(':
                case '[':
                case '{': {
                    if(!token_stack_push(&s, lexer->lookahead)) {
                        return true;
                    }
                    break;
                }
                case ')': {
                    if(token_stack_top(&s) == '(') {
                        token_stack_pop(&s);
                    }
                    break;
                }
                case ']': {
                    if(token_stack_top(&s) == '[') {
                        token_stack_pop(&s);
                    }
                    break;
                }
                case '}': {
                    if(token_stack_top(&s) == '{') {
                        token_stack_pop(&s);
                    }
                    break;
                }
            }
            lexer->advance(lexer, false);
        }
        return true;
    }

    // Content scanning with integrated raw_start detection.
    // The external scanner bypasses tree-sitter's keyword matching, so words
    // like 'false', 'true', 'if', etc. in YAML content between Jinja2 tags
    // don't get tokenized as Jinja2 keywords.
    if(valid_symbols[TOKEN_TYPE_CONTENT]) {
        bool has_content = false;
        // Whether non-whitespace content was consumed. Upstream lexes a
        // content token with maximal munch: once started, '#' (even followed
        // by a keyword) stays content. Only a *fresh* token (nothing or only
        // whitespace so far) may yield to an inline statement or comment.
        bool content_started = false;
        while(!lexer->eof(lexer)) {
            if(lexer->lookahead == '{') {
                lexer->mark_end(lexer);  // Content ends before '{'
                lexer->advance(lexer, false);

                if(lexer->lookahead == '%') {
                    // Could be {% raw %} or a regular control block
                    lexer->advance(lexer, false);  // consume '%'

                    if(valid_symbols[TOKEN_TYPE_RAW_START] && try_match_raw_block(lexer)) {
                        // It's {% raw %}
                        if(has_content) {
                            // Return content first; raw_start will be matched next call
                            lexer->result_symbol = TOKEN_TYPE_CONTENT;
                            return true;
                        }
                        // No content before raw — return raw_start directly
                        lexer->mark_end(lexer);
                        lexer->result_symbol = TOKEN_TYPE_RAW_START;
                        s->is_block_raw = true;
                        return true;
                    }
                    // Regular {%...%} control block — content ends before it
                    if(has_content) {
                        lexer->result_symbol = TOKEN_TYPE_CONTENT;
                        return true;
                    }
                    return false;
                }

                if(lexer->lookahead == '{' || lexer->lookahead == '#') {
                    // {{ or {# delimiter — content ends before it
                    if(has_content) {
                        lexer->result_symbol = TOKEN_TYPE_CONTENT;
                        return true;
                    }
                    return false;
                }

                // '{' followed by something else — it's just content
                has_content = true;
                content_started = true;
                continue;
            }
            if(lexer->lookahead == '#') {
                // A '#' starting '# <keyword>' is an inline statement
                // ('# for', '# if', ...) and '##' starts a comment — but only
                // when no content precedes it in this token. Mid-content '#'
                // stays content (upstream maximal munch). Any other '#'
                // (e.g. YAML comments) always stays content.
                lexer->mark_end(lexer);  // Content ends before '#'
                lexer->advance(lexer, false);
                if(lexer->lookahead == ' ') {
                    lexer->advance(lexer, false);
                    if(match_inline_keyword(lexer)) {
                        if(content_started) {
                            has_content = true;
                            continue;
                        }
                        // Yield: extras skip any whitespace, inline lexes.
                        // (Position resets on false.)
                        return false;
                    }
                    has_content = true;
                    content_started = true;
                    continue;
                }
                if(lexer->lookahead == '#') {
                    if(content_started) {
                        has_content = true;
                        lexer->advance(lexer, false);
                        continue;
                    }
                    if(has_content) {
                        lexer->result_symbol = TOKEN_TYPE_CONTENT;
                        return true;
                    }
                    return false;
                }
                has_content = true;
                content_started = true;
                lexer->advance(lexer, false);
                continue;
            }
            if(!is_white_space(lexer->lookahead) && !is_newline(lexer->lookahead)) {
                content_started = true;
            }
            has_content = true;
            lexer->advance(lexer, false);
        }
        if(has_content) {
            lexer->mark_end(lexer);
            lexer->result_symbol = TOKEN_TYPE_CONTENT;
            return true;
        }
        return false;
    }

    if(valid_symbols[TOKEN_TYPE_RAW_START]) {
        switch(lexer->lookahead) {
            case '{': {
                if(parse_sequence(lexer, "{%")) {
                    if(try_match_raw_block(lexer)) {
                        lexer->result_symbol = TOKEN_TYPE_RAW_START;
                        s->is_block_raw = true;
                        return true;
                    }
                }
                break;
            }
            case '#': {
                lexer->advance(lexer, false);
                if(lexer->lookahead == ' ') {
                    lexer->advance(lexer, false);
                    if(parse_sequence(lexer, "raw")) {
                        skip_white_space(lexer, false);
                        if(is_newline(lexer->lookahead)) {
                            lexer->advance(lexer, false);
                            lexer->result_symbol = TOKEN_TYPE_RAW_START;
                            s->is_block_raw = false;
                            return true;
                        }
                    }
                }
                break;
            }
        }
        return false;
    }

    if(valid_symbols[TOKEN_TYPE_RAW_CHAR]) {
        lexer->result_symbol = TOKEN_TYPE_RAW_CHAR;
        switch(lexer->lookahead) {
            case '{': {
                if(parse_sequence(lexer, "{%")) {
                    skip_char(lexer, '-');
                    skip_white_space(lexer, true);
                    if(parse_sequence(lexer, "endraw")) {
                        skip_white_space(lexer, true);
                        skip_char(lexer, '-');
                        if(parse_sequence(lexer, "%}") && is_matching_raw && s->is_block_raw) {
                            lexer->result_symbol = TOKEN_TYPE_RAW_END;
                            s->is_block_raw = false;
                            return true;
                        }
                    }
                }
                break;
            }
            case '#': {
                lexer->advance(lexer, false);
                if(lexer->lookahead == ' ') {
                    lexer->advance(lexer, false);
                    if(parse_sequence(lexer, "endraw")) {
                        skip_white_space(lexer, false);
                        if(is_newline(lexer->lookahead) && is_matching_raw && !s->is_block_raw) {
                            lexer->result_symbol = TOKEN_TYPE_RAW_END;
                            return true;
                        }
                    }
                }
                break;
                default: {
                    lexer->advance(lexer, false);
                }
            }
        }

        return true;
    }

    return false;
}

void *tree_sitter_jinja_external_scanner_create() {
    return ts_calloc(1, sizeof(Scanner));
}

void tree_sitter_jinja_external_scanner_destroy(void *payload) {
    ts_free(payload);
}

unsigned tree_sitter_jinja_external_scanner_serialize(void *payload, char *buffer) {
    memcpy(buffer, payload, sizeof(Scanner));
    return sizeof(Scanner);
}

void tree_sitter_jinja_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    if(buffer == NULL) {
        return;
    }
    memcpy(payload, buffer, sizeof(Scanner));
}

static inline bool skip_white_space(TSLexer *lexer, bool skip_newline) {
    bool has_skiped = false;
    while(is_white_space(lexer->lookahead) ||
          (skip_newline && is_newline(lexer->lookahead))) {
        lexer->advance(lexer, false);
        has_skiped = true;
    }

    return has_skiped;
}

static inline bool is_white_space(int32_t ch) {
    return ch == ' ' || ch == '\t';
}

static inline bool is_newline(int32_t ch) {
    return ch == '\r' || ch == '\n';
}

static inline bool is_identifier_char(int32_t ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_';
}

// Keywords opening an inline statement ('# <keyword> ...'), mirroring the
// choice() list of the `inline` rule in grammar.js.
static const char *INLINE_KEYWORDS[] = {
    "if",       "endfor",     "elif",         "else",         "endif",
    "endblock", "endwith",    "endfilter",    "endmacro",     "endcall",
    "endset",   "endtrans",   "continue",     "break",        "debug",
    "endautoescape", "do",    "include",      "import",       "set",
    "for",      "with",       "call",         "extends",      "macro",
    "filter",   "block",      "pluralize",    "trans",        "autoescape",
};
static const size_t INLINE_KEYWORD_COUNT =
    sizeof(INLINE_KEYWORDS) / sizeof(INLINE_KEYWORDS[0]);

static inline bool match_inline_keyword(TSLexer *lexer) {
    char word[16];
    size_t len = 0;
    while(is_identifier_char(lexer->lookahead)) {
        if(len < sizeof(word) - 1) {
            word[len++] = (char)lexer->lookahead;
        } else {
            // Longer than any keyword — cannot match.
            return false;
        }
        lexer->advance(lexer, false);
    }
    word[len] = '\0';
    if(len == 0) {
        return false;
    }
    for(size_t i = 0; i < INLINE_KEYWORD_COUNT; ++i) {
        if(strcmp(word, INLINE_KEYWORDS[i]) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool parse_sequence_impl(TSLexer *lexer, char const *sequence, uintptr_t len) {
    uintptr_t pos = 0;

    while(pos < len) {
        if(lexer->lookahead != sequence[pos]) {
            return false;
        }

        lexer->advance(lexer, false);
        ++pos;
    }

    return true;
}

static inline void skip_char(TSLexer *lexer, char ch) {
    if(lexer->lookahead == ch) {
        lexer->advance(lexer, false);
    }
}
