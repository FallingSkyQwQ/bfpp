#include "bfpp/lexer.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static Token *lex_push(Lexer *L, TokType t, int line, int col)
{
    if (L->n == L->cap) {
        L->cap = L->cap ? L->cap * 2 : 128;
        L->toks = xrealloc(L->toks, (size_t)L->cap * sizeof(Token));
    }
    Token *tk = &L->toks[L->n++];
    memset(tk, 0, sizeof(*tk));
    tk->type = t;
    tk->line = line;
    tk->col = col;
    return tk;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ASCII-only classification avoids a locale table lookup per source byte. */
static int ascii_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int ascii_digit(int c)
{
    return c >= '0' && c <= '9';
}

static int ascii_alnum(int c)
{
    return ascii_alpha(c) || ascii_digit(c);
}

/* Reads a quoted literal starting at L->pos (the opening quote). */
static char *lex_quoted(Lexer *L, char quote, int *outlen)
{
    int start_line = L->line, start_col = L->col;
    size_t cap = 16, len = 0;
    char *buf = xmalloc(cap);

    L->pos++;
    L->col++;
    for (;;) {
        char c = L->src[L->pos];
        if (!c || c == '\n')
            lex_error(start_line, start_col, "unterminated %s literal",
                      quote == '"' ? "string" : "character");
        if (c == quote) {
            L->pos++;
            L->col++;
            break;
        }
        if (c == '\\') {
            int v;
            char e;
            L->pos++;
            L->col++;
            e = L->src[L->pos];
            if (!e)
                lex_error(start_line, start_col, "unterminated escape sequence");
            switch (e) {
            case 'n': v = '\n'; break;
            case 't': v = '\t'; break;
            case 'r': v = '\r'; break;
            case '0': v = 0; break;
            case '\\': v = '\\'; break;
            case '\'': v = '\''; break;
            case '"': v = '"'; break;
            case 'x': {
                int h1 = L->src[L->pos + 1];
                int h2 = h1 ? L->src[L->pos + 2] : 0;
                if (hexval(h1) < 0 || hexval(h2) < 0)
                    lex_error(L->line, L->col, "invalid \\x escape");
                v = hexval(h1) * 16 + hexval(h2);
                L->pos += 2;
                L->col += 2;
                break;
            }
            default:
                lex_error(L->line, L->col, "unknown escape '\\%c'", e);
            }
            L->pos++;
            L->col++;
            if (len + 1 >= cap) {
                cap *= 2;
                buf = xrealloc(buf, cap);
            }
            buf[len++] = (char)v;
        } else {
            if (len + 1 >= cap) {
                cap *= 2;
                buf = xrealloc(buf, cap);
            }
            buf[len++] = c;
            L->pos++;
            L->col++;
        }
    }
    buf[len] = '\0';
    *outlen = (int)len;
    return buf;
}

void lex_all(Lexer *L)
{
    const char *s = L->src;

    for (;;) {
        int line, col;
        char c;

        /* whitespace and comments */
        for (;;) {
            c = s[L->pos];
            if (c == '\n') {
                L->pos++;
                L->line++;
                L->col = 1;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
                L->pos++;
                L->col++;
            } else if (c == '/' && s[L->pos + 1] == '/') {
                while (s[L->pos] && s[L->pos] != '\n') {
                    L->pos++;
                    L->col++;
                }
            } else if (c == '/' && s[L->pos + 1] == '*') {
                int sl = L->line, sc = L->col;
                L->pos += 2;
                L->col += 2;
                while (s[L->pos] && !(s[L->pos] == '*' && s[L->pos + 1] == '/')) {
                    if (s[L->pos] == '\n') {
                        L->line++;
                        L->col = 1;
                    } else {
                        L->col++;
                    }
                    L->pos++;
                }
                if (!s[L->pos])
                    lex_error(sl, sc, "unterminated block comment");
                L->pos += 2;
                L->col += 2;
            } else {
                break;
            }
        }

        if (!s[L->pos]) {
            lex_push(L, T_EOF, L->line, L->col);
            return;
        }

        line = L->line;
        col = L->col;
        c = s[L->pos];

        if (ascii_alpha((unsigned char)c) || c == '_') {
            size_t start = L->pos;
            while (ascii_alnum((unsigned char)s[L->pos]) || s[L->pos] == '_') {
                L->pos++;
                L->col++;
            }
            Token *tk = lex_push(L, T_IDENT, line, col);
            tk->s = xstrndup(s + start, L->pos - start);
            tk->slen = (int)(L->pos - start);
            continue;
        }

        if (ascii_digit((unsigned char)c)) {
            long long v = 0;
            while (ascii_digit((unsigned char)s[L->pos])) {
                v = v * 10 + (s[L->pos] - '0');
                if (v > 1000000000LL)
                    lex_error(line, col, "integer literal too large");
                L->pos++;
                L->col++;
            }
            Token *tk = lex_push(L, T_INT, line, col);
            tk->ival = v;
            continue;
        }

        if (c == '"') {
            int len = 0;
            char *str = lex_quoted(L, '"', &len);
            Token *tk = lex_push(L, T_STR, line, col);
            tk->s = str;
            tk->slen = len;
            continue;
        }

        if (c == '\'') {
            int len = 0;
            char *str = lex_quoted(L, '\'', &len);
            if (len != 1) {
                free(str);
                lex_error(line, col, "character literal must contain exactly one byte");
            }
            Token *tk = lex_push(L, T_CHAR, line, col);
            tk->ival = (unsigned char)str[0];
            free(str);
            continue;
        }

        /* two-character operators */
        if (c == '-' && s[L->pos + 1] == '>') {
            lex_push(L, T_ARROW, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '=' && s[L->pos + 1] == '=') {
            lex_push(L, T_EQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '!' && s[L->pos + 1] == '=') {
            lex_push(L, T_NE, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '<' && s[L->pos + 1] == '=') {
            lex_push(L, T_LE, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '>' && s[L->pos + 1] == '=') {
            lex_push(L, T_GE, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '&' && s[L->pos + 1] == '&') {
            lex_push(L, T_ANDAND, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '|' && s[L->pos + 1] == '|') {
            lex_push(L, T_OROR, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '+' && s[L->pos + 1] == '=') {
            lex_push(L, T_PLUSEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '-' && s[L->pos + 1] == '=') {
            lex_push(L, T_MINUSEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '*' && s[L->pos + 1] == '=') {
            lex_push(L, T_STAREQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '/' && s[L->pos + 1] == '=') {
            lex_push(L, T_SLASHEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }
        if (c == '%' && s[L->pos + 1] == '=') {
            lex_push(L, T_PERCENTEQ, line, col);
            L->pos += 2; L->col += 2; continue;
        }

        /* single-character tokens */
        {
            TokType t;
            switch (c) {
            case '+': t = T_PLUS; break;
            case '-': t = T_MINUS; break;
            case '<': t = T_LT; break;
            case '>': t = T_GT; break;
            case '.': t = T_DOT; break;
            case ',': t = T_COMMA; break;
            case '[': t = T_LBRACK; break;
            case ']': t = T_RBRACK; break;
            case '{': t = T_LBRACE; break;
            case '}': t = T_RBRACE; break;
            case '(': t = T_LPAREN; break;
            case ')': t = T_RPAREN; break;
            case ';': t = T_SEMI; break;
            case ':': t = T_COLON; break;
            case '?': t = T_QUESTION; break;
            case '#': t = T_HASH; break;
            case '@': t = T_AT; break;
            case '!': t = T_BANG; break;
            case '~': t = T_TILDE; break;
            case '&': t = T_AMP; break;
            case '^': t = T_CARET; break;
            case '|': t = T_PIPE; break;
            case '$': t = T_DOLLAR; break;
            case '=': t = T_ASSIGN; break;
            case '*': t = T_STAR; break;
            case '/': t = T_SLASH; break;
            case '%': t = T_PERCENT; break;
            default:
                lex_error(line, col, "unexpected character '%c' (0x%02x)",
                          isprint((unsigned char)c) ? c : '?', (unsigned char)c);
            }
            lex_push(L, t, line, col);
            L->pos++;
            L->col++;
        }
    }
}

void lexer_destroy(Lexer *lexer)
{
    int i;
    for (i = 0; i < lexer->n; i++) free(lexer->toks[i].s);
    free(lexer->toks);
    memset(lexer, 0, sizeof(*lexer));
}
