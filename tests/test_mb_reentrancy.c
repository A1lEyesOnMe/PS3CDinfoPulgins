/* mb_query 互斥性 + 所有 return 分支解锁。
 * 两线程各打 20 次，桩里用 inflight 计数断言临界区互斥（max 必须为 1）；
 * 末尾再打一发探针，任何一条返回路径漏解锁都会让探针饿死到 alarm。
 * 桩一律回 404，走"负缓存 + return -1"这条出口。 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1   /* usleep 在 POSIX.1-2008 里是过时项，需要它才声明 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include "musicbrainz.h"

static volatile int inflight = 0;
static volatile int max_inflight = 0;
static volatile int calls = 0;

int mb_host_http_get(const char *host, const char *path, char *response,
                     size_t response_size, size_t *total_out) {
    int cur = __sync_add_and_fetch(&inflight, 1);
    int seen;
    do {
        seen = max_inflight;
        if (cur <= seen) break;
    } while (!__sync_bool_compare_and_swap(&max_inflight, seen, cur));

    __sync_add_and_fetch(&calls, 1);
    (void)host; (void)path;
    usleep(3000);                       /* 放大临界区，暴露并发进入 */

    snprintf(response, response_size, "HTTP/1.1 404 Not Found\r\n\r\n");
    *total_out = 27;
    __sync_sub_and_fetch(&inflight, 1);
    return 404;
}

static void *hammer(void *arg) {
    long tid = (long)(intptr_t)arg;
    CDInfo info;
    char discid[9];

    for (int i = 0; i < 20; i++) {
        snprintf(discid, sizeof discid, "%08x", (unsigned)(tid * 100 + i));
        mb_query(discid, NULL, &info, NULL);
    }
    return NULL;
}

int main(void) {
    pthread_t th[2];
    int calls_before_probe;

    mb_cache_init();

    if (pthread_create(&th[0], NULL, hammer, (void *)1L) != 0) return 2;
    if (pthread_create(&th[1], NULL, hammer, (void *)2L) != 0) return 2;
    pthread_join(th[0], NULL);
    pthread_join(th[1], NULL);

    printf("calls=%d  max_inflight=%d\n", calls, max_inflight);
    calls_before_probe = calls;

    {
        CDInfo info;
#ifndef _WIN32
        alarm(10);
#endif
        int rc = mb_query("0000dead", NULL, &info, NULL);
#ifndef _WIN32
        alarm(0);
#endif
        printf("probe rc=%d (expect -1)\n", rc);
    }

    int ok = 1;
    if (max_inflight != 1) { printf("FAIL: 临界区并发进入 max=%d\n", max_inflight); ok = 0; }
    if (calls_before_probe != 40) {
        printf("FAIL: 并发阶段桩被调用 %d 次，期望 40\n", calls_before_probe);
        ok = 0;
    }
    if (calls != calls_before_probe + 1) {
        printf("FAIL: 探针没有穿过临界区（calls=%d）\n", calls);
        ok = 0;
    }

    printf(ok ? "ALL PASS\n" : "FAILED\n");
    return ok ? 0 : 1;
}
