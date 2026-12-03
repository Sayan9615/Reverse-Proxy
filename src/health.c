#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "../include/server.h"

#define HEALTH_CONNECT_TIMEOUT_MS 1500

/* Verifica daca un backend TCP raspunde folosind socket non-blocking + poll().
   Nu blocheaza serverul daca un IP nu raspunde (timeout maxim 1.5s).
   Intoarce 1 daca e ONLINE, 0 daca e OFFLINE. */
static int tcp_probe_nonblocking(const char *ip, int port, int timeout_ms)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
    {
        return 0;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0)
    {
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0)
    {
        close(sock);
        return 0;
    }

    int alive = 0;
    int res = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    if (res == 0)
    {
        alive = 1;
    }
    else if (errno == EINPROGRESS)
    {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        int poll_res = poll(&pfd, 1, timeout_ms);
        if (poll_res > 0 && (pfd.revents & POLLOUT))
        {
            int so_error = 0;
            socklen_t len = sizeof(so_error);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len) == 0 && so_error == 0)
            {
                alive = 1;
            }
        }
    }

    close(sock);
    return alive;
}

void check_backends_health(LoadBalancer *lb)
{
    /* Copiem lista de servere sub mutex, apoi testam reteaua FARA sa tinem mutex-ul blocat */
    BackendServer snapshot[MAX_BACKEND_SVS];
    int count = 0;

    pthread_mutex_lock(&lb->lock);
    count = lb->count;
    memcpy(snapshot, lb->servers, sizeof(BackendServer) * count);
    pthread_mutex_unlock(&lb->lock);

    int results[MAX_BACKEND_SVS];
    printf("\n------ Verificare Status Backend-uri (poll non-blocking) ------\n");
    for (int i = 0; i < count; i++)
    {
        results[i] = tcp_probe_nonblocking(snapshot[i].ip, snapshot[i].port, HEALTH_CONNECT_TIMEOUT_MS);
        printf("[%s] %s:%d\n",
               results[i] ? "ONLINE" : "OFFLINE",
               snapshot[i].ip, snapshot[i].port);
    }
    printf("---------------------------------------------------------------\n");
    fflush(stdout);

    /* Actualizam starea is_alive sub mutex, apoi trimitem alerte in coada de prioritati */
    int changed[MAX_BACKEND_SVS] = {0};

    pthread_mutex_lock(&lb->lock);
    for (int i = 0; i < count && i < lb->count; i++)
    {
        if (strcmp(lb->servers[i].ip, snapshot[i].ip) == 0 &&
            lb->servers[i].port == snapshot[i].port)
        {
            if (lb->servers[i].is_alive != results[i])
            {
                changed[i] = 1;
            }
            lb->servers[i].is_alive = results[i];
        }
    }
    pthread_mutex_unlock(&lb->lock);

    for (int i = 0; i < count; i++)
    {
        if (changed[i])
        {
            char alert[256];
            if (results[i] == 0)
            {
                snprintf(alert, sizeof(alert),
                         "HEALTH CHECK: Backend %s:%d a devenit OFFLINE!",
                         snapshot[i].ip, snapshot[i].port);
                log_event(LOG_PRIO_WARN, alert);
            }
            else
            {
                snprintf(alert, sizeof(alert),
                         "HEALTH CHECK: Backend %s:%d a revenit ONLINE.",
                         snapshot[i].ip, snapshot[i].port);
                log_event(LOG_PRIO_INFO, alert);
            }
        }
    }
}

/* Thread separat care ruleaza in fundal si verifica periodic backend-urile */
void *health_check_thread_func(void *arg)
{
    LoadBalancer *lb = (LoadBalancer *)arg;

    while (keep_running)
    {
        /* Dormim cate 1 secunda ca thread-ul sa se opreasca rapid la SIGINT */
        for (int sec = 0; sec < HEALTH_CHECK_INTERVAL && keep_running; sec++)
        {
            sleep(1);
        }

        if (!keep_running)
        {
            break;
        }

        printf("\n[HEALTH THREAD] Verificare periodica backend-uri...\n");
        check_backends_health(lb);
    }

    printf("[HEALTH THREAD] Oprit curat.\n");
    return NULL;
}
