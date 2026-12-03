#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <mqueue.h>
#include <pthread.h>
#include "../include/server.h"

#define LOG_FILE "proxy.log"
#define SHUTDOWN_TOKEN "__SHUTDOWN__"

static mqd_t log_mq = (mqd_t)-1;
static pthread_t logger_tid;
static int logger_started = 0;

static const char *prio_to_label(unsigned int prio)
{
    if (prio >= LOG_PRIO_CRIT)
        return "CRIT";
    if (prio == LOG_PRIO_WARN)
        return "WARN";
    return "INFO";
}

/* Scrie o linie formatata in proxy.log cu apeluri POSIX (open, write, close) */
static void write_log_line_to_file(unsigned int prio, const char *message)
{
    int fd = open(LOG_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
    {
        perror("Eroare la deschiderea proxy.log");
        return;
    }

    time_t now = time(NULL);
    struct tm t_buf;
    localtime_r(&now, &t_buf);
    char time_str[32];
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &t_buf);

    char line[LOG_MAX_MSG_SIZE + 96];
    int len = snprintf(line, sizeof(line), "[%s] [%s] [PRIO:%u] %s\n",
                       time_str, prio_to_label(prio), prio, message);
    if (len > 0)
    {
        write(fd, line, len);
    }

    close(fd);
}

/* Thread dedicat de Logging: scoate mesajele din coada POSIX in ordinea prioritatii
   (3=CRIT -> 2=WARN -> 1=INFO -> 0=SHUTDOWN) si le scrie sincronizat in proxy.log */
static void *logger_thread_func(void *arg)
{
    (void)arg;
    char buf[LOG_MAX_MSG_SIZE + 1];

    while (1)
    {
        unsigned int prio = 0;
        ssize_t bytes = mq_receive(log_mq, buf, LOG_MAX_MSG_SIZE, &prio);
        if (bytes < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            perror("[LOGGER THREAD] Eroare la mq_receive");
            break;
        }

        buf[bytes] = '\0';

        if (prio == LOG_PRIO_SHUTDOWN && strcmp(buf, SHUTDOWN_TOKEN) == 0)
        {
            break;
        }

        write_log_line_to_file(prio, buf);

        if (prio >= LOG_PRIO_CRIT)
        {
            printf("[MQ CRITICAL ALERT] %s\n", buf);
            fflush(stdout);
        }
    }

    printf("[LOGGER THREAD] Toate logurile au fost salvate. Thread oprit.\n");
    return NULL;
}

/* Creeaza coada POSIX cu prioritati si porneste thread-ul de Logging */
int logger_init(void)
{
    mq_unlink(LOG_QUEUE_NAME);

    struct mq_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.mq_flags = 0;
    attr.mq_maxmsg = LOG_QUEUE_MAX_MSGS;
    attr.mq_msgsize = LOG_MAX_MSG_SIZE;

    log_mq = mq_open(LOG_QUEUE_NAME, O_CREAT | O_RDWR, 0644, &attr);
    if (log_mq == (mqd_t)-1)
    {
        perror("Eroare la mq_open pentru coada de loguri");
        return -1;
    }

    if (pthread_create(&logger_tid, NULL, logger_thread_func, NULL) != 0)
    {
        perror("Eroare la pthread_create pentru logger_thread");
        mq_close(log_mq);
        mq_unlink(LOG_QUEUE_NAME);
        log_mq = (mqd_t)-1;
        return -1;
    }

    logger_started = 1;
    return 0;
}

/* Apelata in procesele copil inainte de _exit(0) - inchide doar descriptorul local */
void logger_close_child(void)
{
    if (log_mq != (mqd_t)-1)
    {
        mq_close(log_mq);
        log_mq = (mqd_t)-1;
    }
}

/* Trimite semnalul de oprire (prioritate 0 = se proceseaza ultimul, dupa toate alertele),
   asteapta thread-ul de logging si sterge coada POSIX */
void logger_shutdown(void)
{
    if (log_mq != (mqd_t)-1)
    {
        if (logger_started)
        {
            mq_send(log_mq, SHUTDOWN_TOKEN, strlen(SHUTDOWN_TOKEN), LOG_PRIO_SHUTDOWN);
            pthread_join(logger_tid, NULL);
            logger_started = 0;
        }
        mq_close(log_mq);
        mq_unlink(LOG_QUEUE_NAME);
        log_mq = (mqd_t)-1;
    }
}

/* Trimite un mesaj cu prioritate in coada POSIX (fallback direct pe fisier daca coada nu e deschisa) */
void log_event(unsigned int priority, const char *message)
{
    if (message == NULL)
        return;

    size_t len = strlen(message);
    if (len >= LOG_MAX_MSG_SIZE)
    {
        len = LOG_MAX_MSG_SIZE - 1;
    }

    if (log_mq != (mqd_t)-1)
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L; // timeout 200ms ca sa nu blocheze clientii
        if (ts.tv_nsec >= 1000000000L)
        {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }

        if (mq_timedsend(log_mq, message, len, priority, &ts) == 0)
        {
            return;
        }
    }

    /* Fallback sigur daca coada e indisponibila sau plina */
    write_log_line_to_file(priority, message);
}

/* Construieste mesajul de log pentru o cerere si il trimite cu prioritatea potrivita:
   1 = OK (INFO), 2 = FAILOVER (WARN), 3 = 503 ERROR (CRIT) */
void log_request(const char *client_ip, LoadBalancer *lb, int preferred_idx, int used_idx)
{
    char pref_ip[64] = "?";
    int pref_port = 0;
    char used_ip[64] = "?";
    int used_port = 0;

    pthread_mutex_lock(&lb->lock);
    if (preferred_idx >= 0 && preferred_idx < lb->count)
    {
        strncpy(pref_ip, lb->servers[preferred_idx].ip, sizeof(pref_ip) - 1);
        pref_port = lb->servers[preferred_idx].port;
    }
    if (used_idx >= 0 && used_idx < lb->count)
    {
        strncpy(used_ip, lb->servers[used_idx].ip, sizeof(used_ip) - 1);
        used_port = lb->servers[used_idx].port;
    }
    pthread_mutex_unlock(&lb->lock);

    char msg[LOG_MAX_MSG_SIZE];
    unsigned int prio = LOG_PRIO_INFO;

    if (used_idx >= 0 && used_idx == preferred_idx)
    {
        prio = LOG_PRIO_INFO;
        snprintf(msg, sizeof(msg),
                 "Client %s -> Backend %s:%d [OK]",
                 client_ip, used_ip, used_port);
    }
    else if (used_idx >= 0 && preferred_idx >= 0 && used_idx != preferred_idx)
    {
        prio = LOG_PRIO_WARN;
        snprintf(msg, sizeof(msg),
                 "Client %s -> FAILOVER %s:%d -> %s:%d [RECOVERED]",
                 client_ip, pref_ip, pref_port, used_ip, used_port);
    }
    else
    {
        prio = LOG_PRIO_CRIT;
        snprintf(msg, sizeof(msg),
                 "Client %s -> Niciun backend disponibil [503 ERROR]",
                 client_ip);
    }

    log_event(prio, msg);
}

/* Afiseaza in consola un raport complet cu starea fiecarui backend */
void print_stats(LoadBalancer *lb)
{
    pthread_mutex_lock(&lb->lock);

    const char *algo_name = "Round-Robin";
    if (lb->algo == ALGO_IP_HASH)
        algo_name = "IP Hash";
    else if (lb->algo == ALGO_LEAST_CONN)
        algo_name = "Least Connections";

    printf("\n==================== [STATISTICI PROXY] ====================\n");
    printf("Total cereri procesate pana acum: %d\n", lb->total_requests);
    printf("Algoritm activ: %s\n", algo_name);
    printf("------------------------------------------------------------\n");
    printf("%-3s | %-15s | %-5s | %-7s | %-6s | %-10s\n",
           "#", "IP", "Port", "Status", "Active", "Servite");
    printf("----+-----------------+-------+---------+--------+----------\n");
    for (int i = 0; i < lb->count; i++)
    {
        printf("%-3d | %-15s | %-5d | %-7s | %-6d | %-10d\n",
               i + 1,
               lb->servers[i].ip,
               lb->servers[i].port,
               lb->servers[i].is_alive ? "ONLINE" : "OFFLINE",
               lb->servers[i].active_connections,
               lb->servers[i].requests_served);
    }
    printf("============================================================\n\n");

    pthread_mutex_unlock(&lb->lock);
}
