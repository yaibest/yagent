/* drv/: what a conversation with limits may ask for (ya_limits) */
#include "unit.h"
#include "drv/driver.h"
#include <string.h>

static ya_limits given;
static const ya_limits *limits(const ya_conv *t) { return t ? &given : NULL; }

void test_drv(void) {
    static const char *const out[] = { "https://example.com", "http://docs.rs/x?y#z", "https://EN.wikipedia.org:443/wiki", "https://a-b.co.uk./", "https://xn--fiq228c.cn/" };
    static const char *const here[] = {
        NULL, "", "example.com", "ftp://example.com", "file:///etc/passwd", "https://", "https:///x", "http://localhost", "http://localhost.:3000/x", "http://nas/x",
        "http://127.0.0.1", "http://127.1/", "http://2130706433/", "http://0x7f.0.0.1/", "http://1.0x7f/", "http://192.168.1.1:8080/admin", "http://169.254.169.254/latest",
        "http://[::1]/", "http://printer.local", "http://PRINTER.LOCAL./", "http://a.localhost/", "http://git.corp/", "http://x.home.arpa/", "http://db.internal:80",
        "https://example.com@127.0.0.1/", "https://user:pw@example.com/", "http://127.0.0%2e1/", "http://local%68ost.x/", "http://\xef\xbc\x91.0.0.1/", "http://127.0.0.1\\.example.com/",
        "javascript:alert(1)", "HTTPS://example.com" };
    for (size_t i = 0; i < sizeof out / sizeof out[0]; i++) CHECK(ya_url_elsewhere(out[i]));
    for (size_t i = 0; i < sizeof here / sizeof here[0]; i++) CHECK(!ya_url_elsewhere(here[i]));
    char longer[600] = "https://";
    memset(longer + 8, 'a', 500);
    strcpy(longer + 508, ".com");
    CHECK(!ya_url_elsewhere(longer));
    /* a program that says nothing of limits has none */
    int conv;
    ya_host was = YA_HOST;
    YA_HOST.limits = NULL;
    CHECK(!ya_limits_of((const ya_conv *)&conv));
    YA_HOST.limits = limits;
    CHECK(ya_limits_of((const ya_conv *)&conv) == &given && !ya_limits_of(NULL));
    YA_HOST = was;
}
