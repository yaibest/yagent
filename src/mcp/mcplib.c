/* mcplib.h: ycode's MCP library and Claude's own servers, read and written. Values longer than YA_MCP_VALUE_MAX,
 * embedded NULs, names that are not a key's: refused, not cut. */
#include "mcp/mcplib.h"
#include "base/util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

bool ya_mcp_name_ok(const char *name) {
    size_t n = name ? strlen(name) : 0;
    if (!n || n > YA_MCP_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    return true;
}

void ya_mcp_server_free(ya_mcp_server *s) {
    free(s->command); free(s->url);
    for (int i = 0; i < s->nargs; i++) free(s->args[i]);
    for (int i = 0; i < s->nenv; i++) free(s->env[i]);
    for (int i = 0; i < s->nheaders; i++) free(s->headers[i]);
    memset(s, 0, sizeof *s);
}

void ya_mcp_lib_clear(ya_mcp_lib *l) {
    for (int i = 0; i < l->n; i++) ya_mcp_server_free(&l->s[i]);
    l->n = 0;
}

static bool str_ok(yyjson_val *v) {
    return yyjson_is_str(v) && yyjson_get_len(v) <= YA_MCP_VALUE_MAX && !memchr(yyjson_get_str(v), 0, yyjson_get_len(v));
}

/* a server from an object of either shape (ycode's, Claude's): false and *why when it breaks a rule */
static bool server_of(yyjson_val *o, const char *name, ya_mcp_server *s, const char **why) {
    memset(s, 0, sizeof *s);
    if (!ya_mcp_name_ok(name)) { *why = "core-mcp-bad-name"; return false; }
    yb_snprintf(s->name, sizeof s->name, "%s", name);
    const char *type = yyjson_get_str(yyjson_obj_get(o, "transport"));
    if (!type) type = yyjson_get_str(yyjson_obj_get(o, "type"));
    yyjson_val *cmd = yyjson_obj_get(o, "command"), *url = yyjson_obj_get(o, "url");
    s->transport = (type && (!strcmp(type, "http") || !strcmp(type, "sse") || !strcmp(type, "streamable-http"))) || (!cmd && url) ? YA_MCP_HTTP : YA_MCP_STDIO;
    if (s->transport == YA_MCP_STDIO) {
        if (!str_ok(cmd) || !yyjson_get_len(cmd)) { *why = "core-mcp-no-command"; ya_mcp_server_free(s); return false; }
        s->command = yb_strdup(yyjson_get_str(cmd));
    } else {
        if (!str_ok(url) || strncmp(yyjson_get_str(url), "http", 4)) { *why = "core-mcp-no-url"; ya_mcp_server_free(s); return false; }
        s->url = yb_strdup(yyjson_get_str(url));
    }
    yyjson_val *a = yyjson_obj_get(o, "args"), *v, *k;
    size_t i, max;
    yyjson_arr_foreach(a, i, max, v) {
        if (s->nargs == YA_MCP_ITEMS) break;
        if (!str_ok(v)) { *why = "core-mcp-bad-value"; ya_mcp_server_free(s); return false; }
        s->args[s->nargs++] = yb_strdup(yyjson_get_str(v));
    }
    struct { const char *key; char **into; int *n; const char *sep; } maps[] = {
        { "env", s->env, &s->nenv, "=" }, { "headers", s->headers, &s->nheaders, ": " } };
    for (int m = 0; m < 2; m++) {
        yyjson_val *obj = yyjson_obj_get(o, maps[m].key);
        if (!yyjson_is_obj(obj)) continue;
        yyjson_obj_foreach(obj, i, max, k, v) {
            if (*maps[m].n == YA_MCP_ITEMS) break;
            const char *kn = yyjson_get_str(k);
            if (!kn || !*kn || strchr(kn, '=') || strchr(kn, ':') || !str_ok(v) || strlen(kn) > 128) { *why = "core-mcp-bad-value"; ya_mcp_server_free(s); return false; }
            maps[m].into[(*maps[m].n)++] = yb_printf("%s%s%s", kn, maps[m].sep, yyjson_get_str(v));
        }
    }
    yyjson_val *en = yyjson_obj_get(o, "enabled");
    s->enabled = !yyjson_is_bool(en) || yyjson_get_bool(en);
    s->from_claude = yyjson_is_true(yyjson_obj_get(o, "from_claude"));
    return true;
}

bool ya_mcp_server_parse(const char *json, size_t n, ya_mcp_server *out, const char **why) {
    yyjson_doc *d = yyjson_read(json, n, 0);
    yyjson_val *o = yyjson_doc_get_root(d);
    bool ok = yyjson_is_obj(o) && server_of(o, yyjson_get_str(yyjson_obj_get(o, "name")), out, why);
    if (!yyjson_is_obj(o)) { *why = "core-mcp-bad-value"; memset(out, 0, sizeof *out); }
    yyjson_doc_free(d);
    return ok;
}

bool ya_mcp_lib_parse(const char *json, size_t n, ya_mcp_lib *out, char **problems) {
    memset(out, 0, sizeof *out);
    if (problems) *problems = NULL;
    yyjson_read_flag f = YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS;
    yyjson_doc *d = n ? yyjson_read_opts((char *)json, n, f, NULL, NULL) : NULL;
    if (n && !d) return false;
    yyjson_val *root = yyjson_doc_get_root(d);
    if (d && !yyjson_is_obj(root)) { yyjson_doc_free(d); return false; }
    yb_buf why = { 0 };
    yyjson_val *o;
    size_t i, max;
    yyjson_arr_foreach(yyjson_obj_get(root, "servers"), i, max, o) {
        if (!yyjson_is_obj(o)) continue;
        if (out->n == YA_MCP_LIB_MAX) { yb_buf_puts(&why, YB_T("core-mcp-too-many")); yb_buf_puts(&why, "\n"); break; }
        const char *bad = NULL, *name = yyjson_get_str(yyjson_obj_get(o, "name"));
        ya_mcp_server s;
        if (!server_of(o, name, &s, &bad)) {
            char *line = yb_t(bad, name && strlen(name) < 80 ? name : "?", NULL);
            yb_buf_puts(&why, line);
            yb_buf_puts(&why, "\n");
            free(line);
            continue;
        }
        bool dup = false;
        for (int k = 0; k < out->n && !dup; k++) dup = !strcmp(out->s[k].name, s.name);
        if (dup) { ya_mcp_server_free(&s); continue; }
        out->s[out->n++] = s;
    }
    static const char *const clis[YA_MCP_CLIS] = { "claude", "codex" };   /* J43 */
    for (int c = 0; c < YA_MCP_CLIS; c++) {
        yyjson_arr_foreach(yyjson_obj_get(yyjson_obj_get(root, "own_off"), clis[c]), i, max, o) {
            const char *nm = yyjson_get_str(o);
            if (!nm || !ya_mcp_own_name_ok(nm) || out->noff[c] == YA_MCP_OWN_OFF_MAX) continue;
            bool dup = false;
            for (int k = 0; k < out->noff[c] && !dup; k++) dup = !strcmp(out->own_off[c][k], nm);
            if (!dup) yb_snprintf(out->own_off[c][out->noff[c]++], YA_MCP_NAME_MAX + 1, "%s", nm);
        }
    }
    yyjson_doc_free(d);
    if (problems && why.len) *problems = yb_buf_take(&why);
    yb_buf_free(&why);
    return true;
}

int ya_mcp_codex_names(const char *toml, size_t n, char (*names)[YA_MCP_NAME_MAX + 1], unsigned char *http, int cap) {
    int k = 0, cur = -1;   /* cur: the server whose table the lines are in (-1 another table) */
    static const char key[] = "mcp_servers.";
    for (size_t i = 0; i < n && k < cap;) {
        size_t e = i;
        while (e < n && toml[e] != '\n') e++;
        size_t a = i;
        while (a < e && (toml[a] == ' ' || toml[a] == '\t')) a++;
        if (a < e && toml[a] == '[') cur = -1;   /* any header ends the table before */
        else if (cur >= 0 && http && e - a >= 3 && !memcmp(toml + a, "url", 3)) {   /* "url = ..." in a server's own table */
            size_t q = a + 3;
            while (q < e && (toml[q] == ' ' || toml[q] == '\t')) q++;
            if (q < e && toml[q] == '=') http[cur] = 1;
        }
        if (a < e && toml[a] == '[' && !(a + 1 < e && toml[a + 1] == '[')) {   /* a table's header (not an array of tables) */
            a++;
            while (a < e && toml[a] == ' ') a++;
            if (e - a > sizeof key - 1 && !memcmp(toml + a, key, sizeof key - 1)) {
                a += sizeof key - 1;
                char nm[YA_MCP_NAME_MAX + 2];
                size_t len = 0;
                bool ok = true;
                if (a < e && (toml[a] == '"' || toml[a] == '\'')) {   /* a quoted name: to its closing quote */
                    char q = toml[a++];
                    while (a < e && toml[a] != q && len <= YA_MCP_NAME_MAX) { if (toml[a] == '\\') { ok = false; break; } nm[len++] = toml[a++]; }
                    ok = ok && a < e && toml[a] == q;
                    if (ok) a++;   /* (past the quote: the header's "]" next) */
                } else {
                    while (a < e && toml[a] != '.' && toml[a] != ']' && toml[a] != ' ' && len <= YA_MCP_NAME_MAX) nm[len++] = toml[a++];
                }
                nm[len < sizeof nm ? len : sizeof nm - 1] = 0;
                ok = ok && len && len <= YA_MCP_NAME_MAX && memchr(nm, 0, len) == NULL && ya_mcp_own_name_ok(nm);
                int dup = -1;
                for (int x = 0; ok && x < k && dup < 0; x++) if (!strcmp(names[x], nm)) dup = x;
                bool own_table = a < e && toml[a] == ']';   /* [mcp_servers.x], not [mcp_servers.x.env] */
                if (ok && dup < 0) { if (http) http[k] = 0; yb_snprintf(names[k++], YA_MCP_NAME_MAX + 1, "%s", nm); dup = k - 1; }
                if (ok && own_table) cur = dup;
            }
        }
        i = e + 1;
    }
    return k;
}

int ya_mcp_http_status(const char *reply, size_t n) {
    if (!reply || n < 12 || memcmp(reply, "HTTP/", 5)) return 0;
    size_t i = 5;
    while (i < n && i < 16 && reply[i] != ' ') i++;
    if (i + 4 > n || reply[i] != ' ') return 0;
    int code = 0;
    for (size_t k = i + 1; k < i + 4; k++) { if (reply[k] < '0' || reply[k] > '9') return 0; code = code * 10 + (reply[k] - '0'); }
    return code >= 100 ? code : 0;
}

bool ya_mcp_own_name_ok(const char *name) {
    size_t n = name ? strlen(name) : 0;
    if (!n || n > YA_MCP_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) if ((unsigned char)name[i] < 0x20 || name[i] == 0x7f) return false;
    return true;
}

static void put_map(yyjson_mut_doc *d, yyjson_mut_val *o, const char *key, char *const *items, int n, const char *sep) {
    yyjson_mut_val *m = yyjson_mut_obj(d);
    size_t sl = strlen(sep);
    for (int i = 0; i < n; i++) {
        const char *at = strstr(items[i], sep);
        if (!at) continue;
        yyjson_mut_obj_add(m, yyjson_mut_strncpy(d, items[i], (size_t)(at - items[i])), yyjson_mut_strcpy(d, at + sl));
    }
    yyjson_mut_obj_add_val(d, o, key, m);
}

char *ya_mcp_lib_write(const ya_mcp_lib *l, size_t *n) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(d), *arr = yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_val(d, root, "servers", arr);
    for (int i = 0; i < l->n; i++) {
        const ya_mcp_server *s = &l->s[i];
        yyjson_mut_val *o = yyjson_mut_arr_add_obj(d, arr);
        yyjson_mut_obj_add_strcpy(d, o, "name", s->name);
        yyjson_mut_obj_add_str(d, o, "transport", s->transport == YA_MCP_HTTP ? "http" : "stdio");
        if (s->command) yyjson_mut_obj_add_strcpy(d, o, "command", s->command);
        if (s->url) yyjson_mut_obj_add_strcpy(d, o, "url", s->url);
        yyjson_mut_val *a = yyjson_mut_arr(d);
        for (int k = 0; k < s->nargs; k++) yyjson_mut_arr_add_strcpy(d, a, s->args[k]);
        yyjson_mut_obj_add_val(d, o, "args", a);
        put_map(d, o, "env", s->env, s->nenv, "=");
        put_map(d, o, "headers", s->headers, s->nheaders, ": ");
        yyjson_mut_obj_add_bool(d, o, "enabled", s->enabled);
        if (s->from_claude) yyjson_mut_obj_add_bool(d, o, "from_claude", true);
    }
    if (l->noff[YA_MCP_CLI_CLAUDE] || l->noff[YA_MCP_CLI_CODEX]) {   /* J43 */
        yyjson_mut_val *off = yyjson_mut_obj(d);
        static const char *const clis[YA_MCP_CLIS] = { "claude", "codex" };
        for (int c = 0; c < YA_MCP_CLIS; c++) {
            yyjson_mut_val *a = yyjson_mut_arr(d);
            for (int k = 0; k < l->noff[c]; k++) yyjson_mut_arr_add_strcpy(d, a, l->own_off[c][k]);
            yyjson_mut_obj_add_val(d, off, clis[c], a);
        }
        yyjson_mut_obj_add_val(d, root, "own_off", off);
    }
    char *out = yyjson_mut_write(d, YYJSON_WRITE_PRETTY, n);
    yyjson_mut_doc_free(d);
    return out;
}

static int servers_of(yyjson_val *obj, ya_mcp_server *out, int at, int cap) {
    yyjson_val *k, *v;
    size_t i, max;
    if (!yyjson_is_obj(obj)) return at;
    yyjson_obj_foreach(obj, i, max, k, v) {
        if (at == cap) break;
        const char *why = NULL;
        if (yyjson_is_obj(v) && server_of(v, yyjson_get_str(k), &out[at], &why)) at++;
    }
    return at;
}

int ya_mcp_import_claude(const char *json, size_t n, const char *project, ya_mcp_server *out, int cap) {
    yyjson_doc *d = yyjson_read(json, n, 0);
    yyjson_val *root = yyjson_doc_get_root(d);
    int k = 0;
    if (yyjson_is_obj(root)) {
        k = servers_of(yyjson_obj_get(root, "mcpServers"), out, 0, cap);
        if (project) k = servers_of(yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(root, "projects"), project), "mcpServers"), out, k, cap);
    }
    yyjson_doc_free(d);
    return k;
}

/* ---- the connection test's answers (HTTP) ---- */

static int reply_of(yyjson_val *o, long long id, int *tools, char *err, size_t errcap) {
    if (!yyjson_is_obj(o)) return -1;
    yyjson_val *v = yyjson_obj_get(o, "id");
    if (!yyjson_is_int(v) || yyjson_get_sint(v) != id) return -1;
    yyjson_val *res = yyjson_obj_get(o, "result"), *e = yyjson_obj_get(o, "error");
    if (yyjson_is_obj(res)) {
        yyjson_val *t = yyjson_obj_get(res, "tools");
        *tools = yyjson_is_arr(t) ? (int)yyjson_arr_size(t) : -1;
        return 1;
    }
    const char *m = yyjson_get_str(yyjson_obj_get(e, "message"));
    if (errcap) {
        yb_snprintf(err, errcap, "%s", m ? m : "error");
        for (char *c = err; *c; c++) if ((unsigned char)*c < 0x20) *c = ' ';
    }
    return 0;
}

int ya_mcp_http_reply(const char *body, size_t n, long long id, int *tools, char *err, size_t errcap) {
    *tools = -1;
    if (errcap) err[0] = 0;
    if (!body || !n) return -1;
    if (n > YA_MCP_REPLY_MAX) n = YA_MCP_REPLY_MAX;
    yyjson_doc *d = yyjson_read(body, n, 0);   /* a JSON answer (an object, or a batch) */
    if (d) {
        yyjson_val *root = yyjson_doc_get_root(d), *x;
        int r = -1;
        if (yyjson_is_arr(root)) { size_t i, max; yyjson_arr_foreach(root, i, max, x) if (r < 0) r = reply_of(x, id, tools, err, errcap); }
        else r = reply_of(root, id, tools, err, errcap);
        yyjson_doc_free(d);
        return r;
    }
    for (const char *p = body, *end = body + n; p < end;) {   /* server-sent events: each "data:" line's JSON */
        const char *nl = memchr(p, '\n', (size_t)(end - p)), *le = nl ? nl : end;
        if (le - p > 5 && !memcmp(p, "data:", 5)) {
            const char *j = p + 5;
            while (j < le && *j == ' ') j++;
            size_t jn = (size_t)(le - j);
            while (jn && (j[jn - 1] == '\r' || j[jn - 1] == ' ')) jn--;
            yyjson_doc *e = jn ? yyjson_read(j, jn, 0) : NULL;
            int r = e ? reply_of(yyjson_doc_get_root(e), id, tools, err, errcap) : -1;
            yyjson_doc_free(e);
            if (r >= 0) return r;
        }
        p = nl ? nl + 1 : end;
    }
    return -1;
}

bool ya_mcp_session_header(const char *headers, size_t n, char *out, size_t cap) {
    static const char want[] = "mcp-session-id:";
    if (cap) out[0] = 0;
    for (const char *p = headers, *end = headers ? headers + n : NULL; p && p < end;) {
        const char *nl = memchr(p, '\n', (size_t)(end - p)), *le = nl ? nl : end;
        size_t k = 0;
        while (k < sizeof want - 1 && p + k < le && (p[k] | 0x20) == want[k]) k++;   /* (':' and '-' unchanged by | 0x20) */
        if (k == sizeof want - 1) {
            const char *v = p + k;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            size_t vn = (size_t)(le - v);
            while (vn && (v[vn - 1] == '\r' || v[vn - 1] == ' ')) vn--;
            if (!vn || vn >= cap) return false;
            for (size_t i = 0; i < vn; i++) if ((unsigned char)v[i] < 0x21 || (unsigned char)v[i] > 0x7e) return false;   /* visible ASCII only */
            memcpy(out, v, vn);
            out[vn] = 0;
            return true;
        }
        p = nl ? nl + 1 : end;
    }
    return false;
}
