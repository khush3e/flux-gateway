/*
 * benchmark.c — Custom load generator and benchmarking tool for Traffic Gateway
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <errno.h>

#define CHUNK_SIZE 4096

typedef struct {
    char host[256];
    int port;
    int connections;
    int bytes_per_conn;
    int thread_id;

    long total_bytes;
    int success_count;
    int error_count;
    double *latencies; // in milliseconds
} thread_arg_t;

static double get_time_ms() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static int connect_to(const char *host, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host, &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void *worker_thread(void *arg) {
    thread_arg_t *t = (thread_arg_t *)arg;
    t->latencies = malloc(sizeof(double) * t->connections);
    char buf[CHUNK_SIZE];
    memset(buf, 'A', CHUNK_SIZE);

    for (int i = 0; i < t->connections; i++) {
        double start = get_time_ms();
        int fd = connect_to(t->host, t->port);
        if (fd < 0) {
            t->error_count++;
            continue;
        }

        int bytes_sent = 0;
        int bytes_received = 0;
        int failed = 0;

        while (bytes_sent < t->bytes_per_conn || bytes_received < t->bytes_per_conn) {
            if (bytes_sent < t->bytes_per_conn) {
                int to_send = t->bytes_per_conn - bytes_sent;
                if (to_send > CHUNK_SIZE) to_send = CHUNK_SIZE;
                ssize_t n = write(fd, buf, to_send);
                if (n < 0) { failed = 1; break; }
                bytes_sent += n;
            }

            if (bytes_received < t->bytes_per_conn) {
                int to_recv = t->bytes_per_conn - bytes_received;
                if (to_recv > CHUNK_SIZE) to_recv = CHUNK_SIZE;
                ssize_t n = read(fd, buf, to_recv);
                if (n <= 0) { failed = 1; break; }
                bytes_received += n;
            }
        }

        close(fd);
        double end = get_time_ms();
        if (failed) {
            t->error_count++;
        } else {
            t->success_count++;
            t->total_bytes += bytes_received;
            t->latencies[i] = end - start;
        }
    }
    return NULL;
}

static int compare_doubles(const void *a, const void *b) {
    double arg1 = *(const double*)a;
    double arg2 = *(const double*)b;
    if (arg1 < arg2) return -1;
    if (arg1 > arg2) return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 6) {
        fprintf(stderr, "Usage: %s <host> <port> <threads> <connections_per_thread> <bytes_per_conn>\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    int port = atoi(argv[2]);
    int num_threads = atoi(argv[3]);
    int conns_per_thread = atoi(argv[4]);
    int bytes_per_conn = atoi(argv[5]);

    pthread_t *threads = malloc(sizeof(pthread_t) * num_threads);
    thread_arg_t *args = calloc(num_threads, sizeof(thread_arg_t));

    printf("Starting benchmark: %d threads, %d connections/thread, %d bytes/connection\n",
           num_threads, conns_per_thread, bytes_per_conn);
    
    double start_time = get_time_ms();

    for (int i = 0; i < num_threads; i++) {
        strncpy(args[i].host, host, sizeof(args[i].host));
        args[i].port = port;
        args[i].connections = conns_per_thread;
        args[i].bytes_per_conn = bytes_per_conn;
        args[i].thread_id = i;
        pthread_create(&threads[i], NULL, worker_thread, &args[i]);
    }

    long total_bytes = 0;
    int total_success = 0;
    int total_errors = 0;
    
    double *all_latencies = malloc(sizeof(double) * num_threads * conns_per_thread);
    int latency_count = 0;

    for (int i = 0; i < num_threads; i++) {
        pthread_join(threads[i], NULL);
        total_bytes += args[i].total_bytes;
        total_success += args[i].success_count;
        total_errors += args[i].error_count;
        
        for(int j = 0; j < args[i].success_count; j++) {
            all_latencies[latency_count++] = args[i].latencies[j];
        }
        free(args[i].latencies);
    }
    
    double end_time = get_time_ms();
    double duration_s = (end_time - start_time) / 1000.0;

    qsort(all_latencies, latency_count, sizeof(double), compare_doubles);

    printf("\n--- Benchmark Results ---\n");
    printf("Total Connections: %d (Success: %d, Errors: %d)\n", total_success + total_errors, total_success, total_errors);
    printf("Total Data Relayed: %.2f MB\n", (double)total_bytes / (1024 * 1024));
    printf("Time Taken: %.2f seconds\n", duration_s);
    printf("Throughput: %.2f connections/sec\n", (double)total_success / duration_s);
    printf("Throughput: %.2f MB/sec\n", ((double)total_bytes / (1024 * 1024)) / duration_s);
    
    if (latency_count > 0) {
        printf("\nLatency (ms):\n");
        printf("  Min: %.2f\n", all_latencies[0]);
        printf("  p50: %.2f\n", all_latencies[(int)(latency_count * 0.50)]);
        printf("  p95: %.2f\n", all_latencies[(int)(latency_count * 0.95)]);
        printf("  p99: %.2f\n", all_latencies[(int)(latency_count * 0.99)]);
        printf("  Max: %.2f\n", all_latencies[latency_count - 1]);
    }

    free(threads);
    free(args);
    free(all_latencies);
    return 0;
}
