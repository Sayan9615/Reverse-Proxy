#ifndef SERVER_H
#define SERVER_H

#include <pthread.h>
#include <signal.h>

#define MAX_BACKEND_SVS 10
#define HEALTH_CHECK_INTERVAL 5

/* Constante pentru coada de mesaje POSIX cu prioritati (Logging & Alerte) */
#define LOG_QUEUE_NAME "/pso_proxy_logs"
#define LOG_MAX_MSG_SIZE 512
#define LOG_QUEUE_MAX_MSGS 10

#define LOG_PRIO_SHUTDOWN 0
#define LOG_PRIO_INFO     1
#define LOG_PRIO_WARN     2
#define LOG_PRIO_CRIT     3

typedef struct
{
    char ip[64];
    int port;
    int is_alive;           // activ = 1, inactiv = 0 (pentru Health check)
    int requests_served;    // cate cereri a servit acest backend
    int active_connections; // cate conexiuni sunt deschise chiar acum (in mmap)

} BackendServer;

/* Mesaj trimis prin pipe de la procesul copil la parinte */
typedef struct
{
    int preferred_idx; // backend-ul ales initial de parinte
    int used_idx;      // backend-ul care a raspuns efectiv (-1 daca niciunul)
} StatsMessage;

// definirea structurii algoritmului
typedef enum
{
    ALGO_ROUND_ROBIN = 0,
    ALGO_IP_HASH = 1,
    ALGO_LEAST_CONN = 2
} Algorithm;

typedef struct
{
    BackendServer servers[MAX_BACKEND_SVS];
    int count;
    int curent_idx;       // (pentru round robin)
    int total_requests;   // total cereri procesate (in memorie partajata)
    Algorithm algo;       // algoritmul de load balancing (din config.txt)
    pthread_mutex_t lock; // mutex partajat intre thread-uri si procese (PTHREAD_PROCESS_SHARED)

} LoadBalancer;

/* Flag global sigur pentru semnale (folosit de main si de thread-ul de Health Check) */
extern volatile sig_atomic_t keep_running;

/* Sincronizare LoadBalancer in memorie partajata */
void lb_init_mutex(LoadBalancer *lb);
void lb_destroy_mutex(LoadBalancer *lb);

/* Configurare, Health Check (thread + poll), Load Balancing */
void load_config(LoadBalancer *lb, const char *filepath);
void check_backends_health(LoadBalancer *lb);
void *health_check_thread_func(void *arg);
int select_backend(LoadBalancer *lb, const char *client_ip); // -1 daca nu exista backend viu

/* Reverse Proxy (non-blocking connect + HTTP headers) si endpoint /status */
int forward_to_backend(LoadBalancer *lb, int preferred_idx, int client_fd,
                       const char *client_ip, const char *request, int req_len);
void send_status_response(LoadBalancer *lb, int client_fd);

/* Logger asincron prin coada POSIX cu prioritati (mq_open / mq_send / mq_receive) */
int logger_init(void);
void logger_close_child(void);
void logger_shutdown(void);
void log_event(unsigned int priority, const char *message);
void log_request(const char *client_ip, LoadBalancer *lb, int preferred_idx, int used_idx);
void print_stats(LoadBalancer *lb);

#endif
