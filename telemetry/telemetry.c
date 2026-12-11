/*
 * telemetry.c - Program 3: telemetry client.            Owner: Mahathevan
 *
 * Every 1000 ms (P10): ask the broker for counters (MsgSend), build a JSON
 * report and send it by UDP to the Python dashboard on the Windows host.
 *
 * VirtualBox host-only network: the Windows host is usually 192.168.56.1
 * (ipconfig -> "VirtualBox Host-Only Network"). VMware does NOT use 10.0.2.2
 * either: pass the Windows host's VMnet8 IP.
 *
 * Usage: telemetry --host <windows-ip> [--port 5005] [--mode baseline|fixed]
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <unistd.h>

#include "haze_util.h"
#include "msg.h"

#define REPORT_PERIOD_MS 1000u

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* Alarm band for a PM2.5 value. Uses the same constants as the sensor/alarm,
 * so the dashboard does not need its own copy of the thresholds. */
static const char *state_name(float pm25)
{
    if (pm25 >= HAZE_PM25_DANGER) {
        return "DANGER";
    }
    if (pm25 >= HAZE_PM25_WARNING) {
        return "WARNING";
    }
    return "NORMAL";
}

/* Build the JSON report. Returns its length, or -1 if it did not fit. */
static int build_report(char *buf, size_t size, haze_mode_t mode, const haze_counters_t *c)
{
    /* TODO(Mahathevan): deadline_misses and torn_reads live in the sensor
     * program (alarm.csv / reporter). Add them here once Kesava exposes a
     * counter source - the dashboard already prints them when present. */
    int n = snprintf(buf, size,
        "{\"t_ms\":%llu,\"mode\":\"%s\",\"pm25\":%.1f,\"state\":\"%s\",\"last_seq\":%u,"
        "\"accepted\":%u,\"rejected\":%u,"
        "\"alarm_pulses_sent\":%u,\"alarm_pulses_failed\":%u,"
        "\"rej\":{\"malformed\":%u,\"magic\":%u,\"checksum\":%u,\"token\":%u,\"sensor\":%u,\"replay\":%u}}",
        (unsigned long long)(haze_now_ns() / 1000000ull), haze_mode_name(mode),
        c->last_pm25, state_name(c->last_pm25), c->last_seq,
        c->accepted, c->rejected_total,
        c->alarm_pulses_sent, c->alarm_pulses_failed,
        c->rejected[HAZE_REJ_MALFORMED], c->rejected[HAZE_REJ_MAGIC],
        c->rejected[HAZE_REJ_CHECKSUM], c->rejected[HAZE_REJ_TOKEN],
        c->rejected[HAZE_REJ_SENSOR], c->rejected[HAZE_REJ_REPLAY]);
    return (n < 0 || (size_t)n >= size) ? -1 : n;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    haze_mode_t mode = haze_parse_mode(argc, argv);
    const char *host = haze_arg(argc, argv, "--host", NULL);
    const char *port_arg = haze_arg(argc, argv, "--port", NULL);
    int port = (port_arg != NULL) ? atoi(port_arg) : HAZE_UDP_PORT;

    if (host == NULL || port < 1 || port > 65535) {
        fprintf(stderr, "usage: telemetry --host <windows-ip> [--port %d] [--mode baseline|fixed]\n",
                HAZE_UDP_PORT);
        return EXIT_FAILURE;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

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
        close(sock);
        return EXIT_FAILURE;
    }

    int broker = -1;
    printf("[telemetry] sending to %s:%d, mode=%s\n", host, port, haze_mode_name(mode));

    while (!g_stop) {
        haze_sleep_ms(REPORT_PERIOD_MS);

        /* The broker may start after us or restart: (re)connect lazily. */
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

        char json[640];
        int n = build_report(json, sizeof json, mode, &c);
        if (n < 0) {
            fprintf(stderr, "[telemetry] report too long, skipped\n");
            continue;
        }
        if (sendto(sock, json, (size_t)n, 0, (struct sockaddr *)&dst, sizeof dst) == -1) {
            perror("[telemetry] sendto");
        }
    }

    printf("[telemetry] stopping\n");
    if (broker != -1) {
        name_close(broker);
    }
    close(sock);
    return EXIT_SUCCESS;
}