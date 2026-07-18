#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

int main(int argc, char **argv) {
    if (argc != 4) return 1;
    int port = atoi(argv[1]);
    const char *infile = argv[2];
    const char *outfile = argv[3];

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("connect");
        return 1;
    }

    FILE *fin = fopen(infile, "rb");
    if (!fin) return 1;
    fseek(fin, 0, SEEK_END);
    long size = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    char *buf = malloc(size);
    fread(buf, 1, size, fin);
    fclose(fin);

    const char *p = buf;
    long remaining = size;
    while (remaining > 0) {
        ssize_t n = write(fd, p, remaining);
        if (n <= 0) break;
        p += n;
        remaining -= n;
    }
    shutdown(fd, SHUT_WR);

    FILE *fout = fopen(outfile, "wb");
    char recvbuf[8192];
    while (1) {
        ssize_t n = read(fd, recvbuf, sizeof(recvbuf));
        if (n <= 0) break;
        fwrite(recvbuf, 1, n, fout);
    }
    fclose(fout);
    close(fd);
    free(buf);
    return 0;
}
