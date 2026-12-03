#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/server.h"

/* Initializeaza mutex-ul din memoria partajata cu atributul PTHREAD_PROCESS_SHARED,
   ca sa sincronizeze atat thread-urile din parinte, cat si procesele copil (fork). */
void lb_init_mutex(LoadBalancer *lb)
{
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) != 0)
    {
        perror("Eroare la pthread_mutexattr_init");
        exit(-1);
    }

    if (pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) != 0)
    {
        perror("Eroare la pthread_mutexattr_setpshared");
        pthread_mutexattr_destroy(&attr);
        exit(-1);
    }

    if (pthread_mutex_init(&lb->lock, &attr) != 0)
    {
        perror("Eroare la pthread_mutex_init");
        pthread_mutexattr_destroy(&attr);
        exit(-1);
    }

    pthread_mutexattr_destroy(&attr);
}

void lb_destroy_mutex(LoadBalancer *lb)
{
    pthread_mutex_destroy(&lb->lock);
}

/* Least Connections: alege backend-ul viu cu cele mai putine conexiuni active.
   In caz de egalitate, porneste cautarea de la curent_idx ca sa distribuie uniform.
   Apelata cu lb->lock detinut. */
static int select_least_conn(LoadBalancer *lb)
{
    int best_idx = -1;
    int min_conn = -1;

    for (int i = 0; i < lb->count; i++)
    {
        int idx = (lb->curent_idx + i) % lb->count;

        if (lb->servers[idx].is_alive)
        {
            int conn = lb->servers[idx].active_connections;
            if (best_idx == -1 || conn < min_conn)
            {
                min_conn = conn;
                best_idx = idx;
            }
        }
    }

    if (best_idx != -1)
    {
        lb->curent_idx = (best_idx + 1) % lb->count;
    }

    return best_idx;
}

/* Hash djb2 pe un string (aici: IP-ul clientului) */
static unsigned long hash_djb2(const char *str)
{
    unsigned long hash = 5381;
    int c;

    while ((c = (unsigned char)*str++) != 0)
    {
        hash = ((hash << 5) + hash) + c; /* hash * 33 + c */
    }

    return hash;
}

/* Round-Robin: pornim de la curent_idx si cautam primul backend viu.
   Apelata cu lb->lock detinut. */
static int select_round_robin(LoadBalancer *lb)
{
    for (int i = 0; i < lb->count; i++)
    {
        int idx = (lb->curent_idx + i) % lb->count;

        if (lb->servers[idx].is_alive)
        {
            lb->curent_idx = (idx + 1) % lb->count;
            return idx;
        }
    }

    return -1;
}

/* IP Hash: acelasi IP de client ajunge mereu la acelasi backend (cat timp
   setul de backend-uri vii nu se schimba). Hash-ul se calculeaza modulo
   numarul de backend-uri VII, apoi alegem al k-lea backend viu.
   Apelata cu lb->lock detinut. */
static int select_ip_hash(LoadBalancer *lb, const char *client_ip)
{
    int alive = 0;

    for (int i = 0; i < lb->count; i++)
    {
        if (lb->servers[i].is_alive)
        {
            alive++;
        }
    }

    if (alive == 0)
    {
        return -1;
    }

    int k = (int)(hash_djb2(client_ip) % (unsigned long)alive);

    for (int i = 0; i < lb->count; i++)
    {
        if (lb->servers[i].is_alive)
        {
            if (k == 0)
            {
                return i;
            }
            k--;
        }
    }

    return -1; /* nu se ajunge aici */
}

/* Intoarce indexul backend-ului ales, sau -1 daca niciun backend nu e viu.
   Protejata de mutex-ul lb->lock (atat fata de thread-ul de Health Check,
   cat si fata de procesele copil). */
int select_backend(LoadBalancer *lb, const char *client_ip)
{
    pthread_mutex_lock(&lb->lock);

    int chosen = -1;
    if (lb->count > 0)
    {
        switch (lb->algo)
        {
        case ALGO_IP_HASH:
            chosen = select_ip_hash(lb, client_ip);
            break;

        case ALGO_LEAST_CONN:
            chosen = select_least_conn(lb);
            break;

        case ALGO_ROUND_ROBIN:
        default:
            chosen = select_round_robin(lb);
            break;
        }
    }

    pthread_mutex_unlock(&lb->lock);
    return chosen;
}
