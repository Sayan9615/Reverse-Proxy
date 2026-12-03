#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <pthread.h>
#include "../include/server.h"

#define PORT 8080

/* Flag-uri volatile sig_atomic_t (sigure pentru signal handlere POSIX) */
volatile sig_atomic_t reload_request = 0;
volatile sig_atomic_t keep_running = 1;
volatile sig_atomic_t stats_request = 0;

void handle_sighup(int sig)
{
    (void)sig;
    reload_request = 1;
}

void handle_sigint(int sig)
{
    (void)sig;
    keep_running = 0;
}

void handle_sigusr1(int sig)
{
    (void)sig;
    stats_request = 1;
}

/* Citeste toate mesajele de statistici disponibile in pipe (non-blocking)
   si actualizeaza contoarele din LoadBalancer sub protectia mutex-ului */
static void drain_stats_pipe(int pipe_read_fd, LoadBalancer *lb)
{
    StatsMessage stat_msg;
    while (read(pipe_read_fd, &stat_msg, sizeof(stat_msg)) == sizeof(stat_msg))
    {
        int total_now = 0;
        int served_now = 0;
        int marked_offline = 0;
        char pref_ip[64] = "?";
        int pref_port = 0;
        char used_ip[64] = "?";
        int used_port = 0;

        pthread_mutex_lock(&lb->lock);
        lb->total_requests++;
        total_now = lb->total_requests;

        /* Daca backend-ul ales initial nu a putut raspunde, il marcam OFFLINE */
        if (stat_msg.preferred_idx >= 0 && stat_msg.preferred_idx < lb->count &&
            stat_msg.used_idx != stat_msg.preferred_idx)
        {
            lb->servers[stat_msg.preferred_idx].is_alive = 0;
            strncpy(pref_ip, lb->servers[stat_msg.preferred_idx].ip, sizeof(pref_ip) - 1);
            pref_port = lb->servers[stat_msg.preferred_idx].port;
            marked_offline = 1;
        }

        if (stat_msg.used_idx >= 0 && stat_msg.used_idx < lb->count)
        {
            lb->servers[stat_msg.used_idx].requests_served++;
            served_now = lb->servers[stat_msg.used_idx].requests_served;
            strncpy(used_ip, lb->servers[stat_msg.used_idx].ip, sizeof(used_ip) - 1);
            used_port = lb->servers[stat_msg.used_idx].port;
        }
        pthread_mutex_unlock(&lb->lock);

        if (marked_offline)
        {
            printf("[PIPE IPC] Backend-ul %s:%d a picat! Marcat OFFLINE.\n",
                   pref_ip, pref_port);
        }

        if (stat_msg.used_idx >= 0)
        {
            printf("[PIPE STATS] Total cereri: %d | Servit de %s:%d (cereri pe acest backend: %d)\n",
                   total_now, used_ip, used_port, served_now);
        }
        else
        {
            printf("[PIPE STATS] Total cereri: %d | Cerere respinsa (503 - niciun backend viu)\n",
                   total_now);
        }
    }
}

int main(int argc, char *argv[])
{
    int listen_port = PORT;
    if (argc >= 2)
    {
        int parsed = atoi(argv[1]);
        if (parsed > 0 && parsed <= 65535)
        {
            listen_port = parsed;
        }
    }
    /* Alocam structura LoadBalancer in memorie partajata (mmap) pentru ca
       procesele copil si thread-urile sa partajeze starea in timp real */
    LoadBalancer *lb = mmap(NULL, sizeof(LoadBalancer),
                            PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (lb == MAP_FAILED)
    {
        perror("Eroare la mmap pentru LoadBalancer!");
        exit(-1);
    }
    memset(lb, 0, sizeof(LoadBalancer));

    /* Initializam mutex-ul partajat (PTHREAD_PROCESS_SHARED) */
    lb_init_mutex(lb);

    /* Pornim coada de mesaje POSIX cu prioritati si thread-ul dedicat de Logging */
    if (logger_init() < 0)
    {
        fprintf(stderr, "[WARN] Coada de loguri POSIX nu a putut fi pornita; se va folosi scrierea directa in fisier.\n");
    }

    load_config(lb, "config/config.txt");
    check_backends_health(lb);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);

    sa.sa_handler = handle_sigint;
    sigaction(SIGINT, &sa, NULL);

    sa.sa_handler = handle_sighup;
    sigaction(SIGHUP, &sa, NULL);

    sa.sa_handler = handle_sigusr1;
    sigaction(SIGUSR1, &sa, NULL);

    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN); // evitam oprirea serverului daca un client inchide socket-ul brusc

    int stats_pipe[2];
    if (pipe(stats_pipe) < 0)
    {
        perror("Eroare la crearea Pipe-ului!");
        logger_shutdown();
        lb_destroy_mutex(lb);
        munmap(lb, sizeof(LoadBalancer));
        exit(-1);
    }

    int flags = fcntl(stats_pipe[0], F_GETFL, 0);
    fcntl(stats_pipe[0], F_SETFL, flags | O_NONBLOCK);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0)
    {
        perror("Eroare la crearea socket-ului server!");
        close(stats_pipe[0]);
        close(stats_pipe[1]);
        logger_shutdown();
        lb_destroy_mutex(lb);
        munmap(lb, sizeof(LoadBalancer));
        exit(-1);
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(listen_port);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0)
    {
        perror("Eroare la bind!");
        close(server_fd);
        close(stats_pipe[0]);
        close(stats_pipe[1]);
        logger_shutdown();
        lb_destroy_mutex(lb);
        munmap(lb, sizeof(LoadBalancer));
        exit(-1);
    }

    if (listen(server_fd, 16) < 0)
    {
        perror("Eroare la listen!");
        close(server_fd);
        close(stats_pipe[0]);
        close(stats_pipe[1]);
        logger_shutdown();
        lb_destroy_mutex(lb);
        munmap(lb, sizeof(LoadBalancer));
        exit(-1);
    }

    /* Pornim thread-ul dedicat de Health Check in fundal */
    pthread_t health_tid;
    int health_thread_started = 0;
    if (pthread_create(&health_tid, NULL, health_check_thread_func, lb) != 0)
    {
        perror("Eroare la pornirea thread-ului de Health Check!");
    }
    else
    {
        health_thread_started = 1;
    }

    printf("Serverul asculta pe Portul(%d)... (Endpoint status: http://127.0.0.1:%d/status)\n", listen_port, listen_port);
    char start_msg[128];
    snprintf(start_msg, sizeof(start_msg), "Proxy server pornit pe portul %d.", listen_port);
    log_event(LOG_PRIO_INFO, start_msg);

    while (keep_running)
    {
        drain_stats_pipe(stats_pipe[0], lb);

        if (reload_request)
        {
            printf("\n[INFO SIGHUP] Reload config.txt...\n");
            load_config(lb, "config/config.txt");
            check_backends_health(lb);

            pthread_mutex_lock(&lb->lock);
            for (int i = 0; i < lb->count; i++)
            {
                printf("[Backend Updated] %d IP %s | Port %d\n",
                       i + 1, lb->servers[i].ip, lb->servers[i].port);
            }
            pthread_mutex_unlock(&lb->lock);

            log_event(LOG_PRIO_INFO, "SIGHUP primit: configuratia config.txt a fost reincarcata.");
            reload_request = 0;
        }

        if (stats_request)
        {
            print_stats(lb);
            stats_request = 0;
        }

        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);

        if (client_fd < 0)
        {
            if (errno == EINTR)
            {
                continue; // accept() a fost intrerupt de un semnal (SIGINT, SIGHUP sau SIGUSR1)
            }
            perror("Eroare la accept!");
            continue;
        }

        /* Actualizam statisticile inainte de fork, ca /status sa vada mereu datele la zi */
        drain_stats_pipe(stats_pipe[0], lb);

        char client_ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));

        int pid = fork();

        switch (pid)
        {
        case -1:
            perror("Eroare la fork");
            close(client_fd);
            continue;

        case 0:
            close(stats_pipe[0]);
            close(server_fd);
            printf("\nProces copil (PID: %d), serveste clientul (FD: %d)\n", getpid(), client_fd);

            char buffer[4096] = {0};
            int bytes_read = read(client_fd, buffer, sizeof(buffer) - 1);

            if (bytes_read > 0)
            {
                /* Verificam daca clientul a cerut endpoint-ul intern GET /status */
                if (strncmp(buffer, "GET /status ", 12) == 0 ||
                    strncmp(buffer, "GET /status\r", 12) == 0 ||
                    strncmp(buffer, "GET /status\n", 12) == 0)
                {
                    send_status_response(lb, client_fd);

                    char status_log[128];
                    snprintf(status_log, sizeof(status_log),
                             "Client %s -> GET /status [200 OK]", client_ip);
                    log_event(LOG_PRIO_INFO, status_log);
                }
                else
                {
                    /* Alegem backend-ul folosind mutex-ul partajat din mmap (PTHREAD_PROCESS_SHARED) */
                    int backend_idx = select_backend(lb, client_ip);
                    if (backend_idx >= 0)
                    {
                        pthread_mutex_lock(&lb->lock);
                        printf("[BALANCER] Client %s -> backend %s:%d (active: %d)\n",
                               client_ip,
                               lb->servers[backend_idx].ip,
                               lb->servers[backend_idx].port,
                               lb->servers[backend_idx].active_connections);
                        pthread_mutex_unlock(&lb->lock);
                    }
                    else
                    {
                        printf("[BALANCER] Client %s -> niciun backend disponibil!\n", client_ip);
                    }

                    printf("\n---------- Cerere Primita ----------\n%s\n------------------------------------\n", buffer);

                    int used_backend = -1;
                    if (backend_idx >= 0)
                    {
                        used_backend = forward_to_backend(lb, backend_idx, client_fd,
                                                          client_ip, buffer, bytes_read);
                    }

                    if (used_backend < 0)
                    {
                        const char *msg =
                            "HTTP/1.1 503 Service Unavailable\r\n"
                            "Content-Type: text/plain\r\n"
                            "Connection: close\r\n\r\n"
                            "Niciun backend disponibil\n";
                        write(client_fd, msg, strlen(msg));
                    }

                    /* Trimitem logul cu prioritate in coada POSIX (INFO=1, WARN=2, CRIT=3) */
                    log_request(client_ip, lb, backend_idx, used_backend);

                    /* Trimitem rezultatul catre parinte prin pipe */
                    StatsMessage child_stat;
                    child_stat.preferred_idx = backend_idx;
                    child_stat.used_idx = used_backend;
                    write(stats_pipe[1], &child_stat, sizeof(child_stat));
                }
            }

            fflush(stdout);
            logger_close_child();
            close(stats_pipe[1]);
            close(client_fd);
            _exit(0);

        default:
            close(client_fd);
            break;
        }
    }

    printf("\n\n[SHUTDOWN] SIGINT primit! Se opresc thread-urile si se elibereaza resursele...\n");

    drain_stats_pipe(stats_pipe[0], lb);

    if (health_thread_started)
    {
        pthread_join(health_tid, NULL);
    }

    log_event(LOG_PRIO_INFO, "Proxy server oprit curat (SIGINT).");
    logger_shutdown();

    print_stats(lb);

    close(stats_pipe[0]);
    close(stats_pipe[1]);
    close(server_fd);
    lb_destroy_mutex(lb);
    munmap(lb, sizeof(LoadBalancer));

    printf("[SHUTDOWN] All good!\n");
    return 0;
}
