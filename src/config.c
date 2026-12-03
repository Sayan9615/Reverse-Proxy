#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include "../include/server.h"

void load_config(LoadBalancer *lb, const char *filepath)
{
    int fd = open(filepath, O_RDONLY);
    if (fd < 0)
    {
        perror("Eroare la deschidere config.txt....");
        exit(-1);
    }

    char buffer[1024];
    int bytes_read = read(fd, buffer, sizeof(buffer) - 1);
    if (bytes_read < 0)
    {
        perror("Eroare la citirea config.txt...\nExitting...");
        close(fd);
        exit(-1);
    }
    buffer[bytes_read] = '\0';
    close(fd);

    /* Parsam intr-o lista temporara ca sa tinem mutex-ul blocat cat mai putin */
    BackendServer temp_servers[MAX_BACKEND_SVS];
    int temp_count = 0;
    Algorithm temp_algo = ALGO_ROUND_ROBIN; // implicit, daca lipseste linia ALGORITHM

    for (char *line = strtok(buffer, "\n");
         line != NULL && temp_count < MAX_BACKEND_SVS;
         line = strtok(NULL, "\n"))
    {
        if (line[0] == '#' || line[0] == '\r' || line[0] == '\0')
        {
            continue;
        }

        if (strncmp(line, "ALGORITHM ", 10) == 0)
        {
            char *value = line + 10;
            value[strcspn(value, " \r\n")] = '\0';

            if (strcmp(value, "ip_hash") == 0)
            {
                temp_algo = ALGO_IP_HASH;
            }
            else if (strcmp(value, "round_robin") == 0)
            {
                temp_algo = ALGO_ROUND_ROBIN;
            }
            else if (strcmp(value, "least_conn") == 0)
            {
                temp_algo = ALGO_LEAST_CONN;
            }
            else
            {
                fprintf(stderr, "Algoritm necunoscut in config: %s (folosesc round_robin implicit...)\n", value);
            }
            continue;
        }

        char *space_ptr = strchr(line, ' ');
        if (space_ptr != NULL)
        {
            *space_ptr = '\0';
            strncpy(temp_servers[temp_count].ip, line, 63);
            temp_servers[temp_count].ip[63] = '\0';

            temp_servers[temp_count].port = atoi(space_ptr + 1);
            temp_servers[temp_count].is_alive = 0;
            temp_servers[temp_count].requests_served = 0;
            temp_servers[temp_count].active_connections = 0;

            temp_count++;
        }
    }

    /* Actualizam structura din memoria partajata sub protectia mutex-ului */
    pthread_mutex_lock(&lb->lock);
    memcpy(lb->servers, temp_servers, sizeof(BackendServer) * temp_count);
    lb->count = temp_count;
    lb->curent_idx = 0;
    lb->algo = temp_algo;
    pthread_mutex_unlock(&lb->lock);
}
