#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "../include/server.h"

#define BACKEND_CONNECT_TIMEOUT_MS 2000

/* Conectare TCP cu timeout real folosind socket non-blocking + poll().
   Dupa conectare, socket-ul revine la modul blocking pentru read/write cu SO_RCVTIMEO/SO_SNDTIMEO. */
static int connect_with_timeout(int sock, struct sockaddr_in *addr, int timeout_ms)
{
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0)
    {
        return -1;
    }

    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int res = connect(sock, (struct sockaddr *)addr, sizeof(*addr));
    if (res < 0)
    {
        if (errno != EINPROGRESS)
        {
            return -1;
        }

        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        int poll_res = poll(&pfd, 1, timeout_ms);
        if (poll_res <= 0 || !(pfd.revents & POLLOUT))
        {
            return -1;
        }

        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0 || so_error != 0)
        {
            return -1;
        }
    }

    /* Revenim la modul blocking pentru transferul de date */
    fcntl(sock, F_SETFL, flags);
    return 0;
}

/* Pentru cereri HTTP, adauga header-ul X-Forwarded-For si forteaza Connection: close
   (ca backend-ul sa inchida conexiunea imediat dupa raspuns, fara sa astepte Keep-Alive).
   Pentru mesaje plain-text (ex: testare cu nc), trimite continutul nemodificat. */
static int build_forwarded_request(const char *request, int req_len, const char *client_ip,
                                   char *out_buf, int out_size)
{
    const char *header_end = strstr(request, "\r\n\r\n");
    if (header_end == NULL)
    {
        /* Nu este cerere HTTP completa (probabil test cu nc) - trimitem direct */
        int copy_len = (req_len < out_size) ? req_len : out_size;
        memcpy(out_buf, request, copy_len);
        return copy_len;
    }

    int pos = 0;
    const char *p = request;
    const char *headers_limit = header_end + 2; // include ultimul \r\n al ultimului header
    int has_connection_header = 0;

    while (p < headers_limit)
    {
        const char *line_end = strstr(p, "\r\n");
        if (line_end == NULL || line_end >= headers_limit)
        {
            break;
        }

        int line_len = (int)(line_end - p);

        /* Inlocuim Connection: keep-alive cu Connection: close */
        if (line_len >= 11 && strncasecmp(p, "Connection:", 11) == 0)
        {
            const char *close_hdr = "Connection: close\r\n";
            int hdr_len = (int)strlen(close_hdr);
            if (pos + hdr_len < out_size)
            {
                memcpy(out_buf + pos, close_hdr, hdr_len);
                pos += hdr_len;
            }
            has_connection_header = 1;
        }
        else
        {
            if (pos + line_len + 2 < out_size)
            {
                memcpy(out_buf + pos, p, line_len + 2);
                pos += line_len + 2;
            }
        }

        p = line_end + 2;
    }

    /* Adaugam X-Forwarded-For cu IP-ul real al clientului */
    pos += snprintf(out_buf + pos, (pos < out_size) ? (out_size - pos) : 0,
                    "X-Forwarded-For: %s\r\n", client_ip);

    if (!has_connection_header)
    {
        pos += snprintf(out_buf + pos, (pos < out_size) ? (out_size - pos) : 0,
                        "Connection: close\r\n");
    }

    /* Linie goala care separa header-ele de body */
    pos += snprintf(out_buf + pos, (pos < out_size) ? (out_size - pos) : 0, "\r\n");

    /* Copiem eventualul body al cererii (ex: POST) */
    const char *body = header_end + 4;
    int body_len = req_len - (int)(body - request);
    if (body_len > 0 && pos < out_size)
    {
        if (pos + body_len > out_size)
        {
            body_len = out_size - pos;
        }
        memcpy(out_buf + pos, body, body_len);
        pos += body_len;
    }

    return pos;
}

/* Raspunde direct clientului pentru endpoint-ul intern GET /status */
void send_status_response(LoadBalancer *lb, int client_fd)
{
    char body[2048];
    int pos = 0;

    pthread_mutex_lock(&lb->lock);

    const char *algo_name = "Round-Robin";
    if (lb->algo == ALGO_IP_HASH)
        algo_name = "IP Hash";
    else if (lb->algo == ALGO_LEAST_CONN)
        algo_name = "Least Connections";

    pos += snprintf(body + pos, sizeof(body) - pos,
                    "==================== [PROXY STATUS] ====================\n"
                    "Status:           RUNNING\n"
                    "Algoritm activ:   %s\n"
                    "Total cereri:     %d\n"
                    "--------------------------------------------------------\n"
                    "%-3s | %-15s | %-5s | %-7s | %-6s | %-8s\n"
                    "----+-----------------+-------+---------+--------+--------\n",
                    algo_name, lb->total_requests,
                    "#", "IP", "Port", "Status", "Active", "Servite");

    for (int i = 0; i < lb->count && pos < (int)sizeof(body) - 128; i++)
    {
        pos += snprintf(body + pos, sizeof(body) - pos,
                        "%-3d | %-15s | %-5d | %-7s | %-6d | %-8d\n",
                        i + 1,
                        lb->servers[i].ip,
                        lb->servers[i].port,
                        lb->servers[i].is_alive ? "ONLINE" : "OFFLINE",
                        lb->servers[i].active_connections,
                        lb->servers[i].requests_served);
    }

    pos += snprintf(body + pos, sizeof(body) - pos,
                    "========================================================\n");

    pthread_mutex_unlock(&lb->lock);

    char header[256];
    int hdr_len = snprintf(header, sizeof(header),
                           "HTTP/1.1 200 OK\r\n"
                           "Content-Type: text/plain; charset=utf-8\r\n"
                           "Content-Length: %d\r\n"
                           "Connection: close\r\n\r\n",
                           pos);

    write(client_fd, header, hdr_len);
    write(client_fd, body, pos);
}

/* Trimite cererea clientului catre backend-ul preferat (preferred_idx).
   Daca acel backend a picat intre timp, face FAILOVER automat si incearca
   celelalte backend-uri din lista.
   Intoarce indexul backend-ului care a raspuns, sau -1 daca toate au esuat. */
int forward_to_backend(LoadBalancer *lb, int preferred_idx, int client_fd,
                       const char *client_ip, const char *request, int req_len)
{
    pthread_mutex_lock(&lb->lock);
    int count = lb->count;
    pthread_mutex_unlock(&lb->lock);

    if (count <= 0 || preferred_idx < 0)
    {
        return -1;
    }

    char fwd_request[4608];
    int fwd_len = build_forwarded_request(request, req_len, client_ip,
                                          fwd_request, sizeof(fwd_request));

    for (int attempt = 0; attempt < count; attempt++)
    {
        int idx = (preferred_idx + attempt) % count;

        char target_ip[64];
        int target_port = 0;
        int alive = 0;

        pthread_mutex_lock(&lb->lock);
        if (idx >= lb->count)
        {
            pthread_mutex_unlock(&lb->lock);
            continue;
        }
        alive = lb->servers[idx].is_alive;
        strncpy(target_ip, lb->servers[idx].ip, sizeof(target_ip) - 1);
        target_ip[sizeof(target_ip) - 1] = '\0';
        target_port = lb->servers[idx].port;
        pthread_mutex_unlock(&lb->lock);

        /* La failover (attempt > 0), sarim peste serverele deja stiute ca fiind picate */
        if (attempt > 0 && !alive)
        {
            continue;
        }

        int backend_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (backend_fd < 0)
        {
            perror("Eroare la crearea socket-ului catre backend");
            continue;
        }

        struct sockaddr_in backend_addr;
        memset(&backend_addr, 0, sizeof(backend_addr));
        backend_addr.sin_family = AF_INET;
        backend_addr.sin_port = htons(target_port);
        inet_pton(AF_INET, target_ip, &backend_addr.sin_addr);

        if (connect_with_timeout(backend_fd, &backend_addr, BACKEND_CONNECT_TIMEOUT_MS) < 0)
        {
            printf("[FAILOVER] Backend-ul %s:%d nu raspunde! Se cauta altul...\n",
                   target_ip, target_port);

            pthread_mutex_lock(&lb->lock);
            if (idx < lb->count)
            {
                lb->servers[idx].is_alive = 0;
            }
            pthread_mutex_unlock(&lb->lock);

            close(backend_fd);
            continue;
        }

        /* Timeout de 3 secunde la trimitere si primire raspuns */
        struct timeval tv;
        tv.tv_sec = 3;
        tv.tv_usec = 0;
        setsockopt(backend_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(backend_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        if (attempt > 0)
        {
            printf("[FAILOVER] Cerere redirectionata cu succes catre %s:%d\n",
                   target_ip, target_port);
        }

        /* Incrementam numarul de conexiuni active sub protectia mutex-ului partajat */
        pthread_mutex_lock(&lb->lock);
        if (idx < lb->count)
        {
            lb->servers[idx].active_connections++;
        }
        pthread_mutex_unlock(&lb->lock);

        /* 1. Trimitem cererea (cu X-Forwarded-For si Connection: close) catre backend */
        if (write(backend_fd, fwd_request, fwd_len) < 0)
        {
            perror("Eroare la trimiterea cererii catre backend");
            pthread_mutex_lock(&lb->lock);
            if (idx < lb->count && lb->servers[idx].active_connections > 0)
            {
                lb->servers[idx].active_connections--;
            }
            pthread_mutex_unlock(&lb->lock);
            close(backend_fd);
            continue;
        }

        /* 2. Citim raspunsul de la backend si il trimitem inapoi la client */
        char response_buf[4096];
        int bytes;
        while ((bytes = read(backend_fd, response_buf, sizeof(response_buf))) > 0)
        {
            write(client_fd, response_buf, bytes);
        }

        /* Conexiunea s-a incheiat, scadem contorul din memoria partajata */
        pthread_mutex_lock(&lb->lock);
        if (idx < lb->count && lb->servers[idx].active_connections > 0)
        {
            lb->servers[idx].active_connections--;
        }
        pthread_mutex_unlock(&lb->lock);

        close(backend_fd);
        return idx;
    }

    return -1;
}
