/*
 * telemetry.c - Program 3: telemetry client.            Owner: Mahathevan
 *
 * Every 1000 ms (P10): ask the broker for counters (MsgSend), build a JSON
 * report and send it by UDP to the Python dashboard on the Windows host.
 *
 * VMware does NOT use 10.0.2.2: pass the Windows host's VMware network IP
 * (ipconfig -> "VMware Network Adapter VMnet8" on the laptop).
 *
 * Usage: telemetry --host <windows-ip> [--port 5005] [--mode baseline|fixed]
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <unistd.h>

#include "haze_util.h"
#include "msg.h"

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    haze_mode_t mode = haze_parse_mode(argc, argv);
    const char *host = haze_arg(argc, argv, "--host", NULL);
    int port = atoi(haze_arg(argc, argv, "--port", "5005"));

    if (host == NULL) {
        fprintf(stderr, "usage: telemetry --host <windows-ip> [--port 5005] [--mode baseline|fixed]\n");
        return EXIT_FAILURE;
    }

    haze_set_self_fifo(HAZE_PRIO_TELEMETRY);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock == -1) {
        perror("[telemetry] socket");
        return EXIT_FAILURE;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &dst.sin_addr) != 1) {
        fprintf(stderr, "[telemetry] bad --host '%s'\n", host);
        return EXIT_FAILURE;
    }

    int broker = -1;
    printf("[telemetry] sending to %s:%d, mode=%s\n", host, port, haze_mode_name(mode));

    for (;;) {
        haze_sleep_ms(1000);

        if (broker == -1) {
            broker = name_open(HAZE_BROKER_NAME, 0);
            if (broker == -1) {
                printf("[telemetry] waiting for broker...\n");
                continue;
            }
        }

        haze_get_counters_msg_t req = { .type = HAZE_MSG_GET_COUNTERS };
        haze_counters_t c;
        if (MsgSend(broker, &req, sizeof req, &c, sizeof c) == -1) {
            perror("[telemetry] MsgSend");
            name_close(broker);
            broker = -1;
            continue;
        }

        /* TODO(Mahathevan): add alarm state, deadline misses, torn reads
         * (needs a counter source from the sensor program - agree with Sai/Kesava). */
        char json[512];
        int n = snprintf(json, sizeof json,
            "{\"t_ms\":%llu,\"mode\":\"%s\",\"pm25\":%.1f,\"last_seq\":%u,"
            "\"accepted\":%u,\"rejected\":%u,"
            "\"rej\":{\"malformed\":%u,\"magic\":%u,\"checksum\":%u,\"token\":%u,\"sensor\":%u,\"replay\":%u}}",
            (unsigned long long)(haze_now_ns() / 1000000ull), haze_mode_name(mode),
            c.last_pm25, c.last_seq, c.accepted, c.rejected_total,
            c.rejected[HAZE_REJ_MALFORMED], c.rejected[HAZE_REJ_MAGIC],
            c.rejected[HAZE_REJ_CHECKSUM], c.rejected[HAZE_REJ_TOKEN],
            c.rejected[HAZE_REJ_SENSOR], c.rejected[HAZE_REJ_REPLAY]);

        if (sendto(sock, json, (size_t)n, 0, (struct sockaddr *)&dst, sizeof dst) == -1) {
            perror("[telemetry] sendto");
        }
    }

    close(sock);
    return EXIT_SUCCESS;
}
