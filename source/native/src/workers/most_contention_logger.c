#define _POSIX_C_SOURCE 200809L
#include "diag_link.h"
#include "gauge_core.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

enum { REPLY_CAP = 512 };

struct request_counts {
    unsigned reply, refused, timeout, lost, invalid;
};

static unsigned number(const char *s, unsigned lo, unsigned hi) {
    char *end;
    unsigned long n=strtoul(s,&end,10);
    if (!*s || *end || n<lo || n>hi) {
        fprintf(stderr,"Invalid number: %s\n",s);
        exit(2);
    }
    return (unsigned)n;
}

static void wait_ms(unsigned ms) {
    uint64_t until=bd_mono_ms()+ms, now;
    while (diag_running && (now=bd_mono_ms())<until)
        poll(0,0,(int)(until-now));
}

static int logged_request(struct diag_link *link, const char *label,
                          const unsigned char *request, unsigned request_size,
                          const unsigned char *prefix, unsigned prefix_size,
                          unsigned char *reply, unsigned reply_size,
                          struct request_counts *counts) {
    unsigned negative=0;
    uint64_t started=bd_mono_ms();
    int n=diag_link_request(link,0x12,request,request_size,prefix,prefix_size,
                            reply,reply_size,800,&negative);
    uint64_t ended=bd_mono_ms();
    printf("mono_ms=%llu request=%s result=%d nrc=%02X elapsed_ms=%llu",
           (unsigned long long)started,label,n,negative,
           (unsigned long long)(ended-started));
    if (n>=0) {
        unsigned shown=(unsigned)n<32u ? (unsigned)n : 32u;
        fputs(" reply=",stdout);
        for (unsigned i=0;i<shown;++i) printf("%02X",reply[i]);
        if ((unsigned)n>shown) fputs("...",stdout);
        if ((unsigned)n<prefix_size || memcmp(reply,prefix,prefix_size)) {
            fputs(" classification=invalid",stdout);
            ++counts->invalid;
        } else {
            fputs(" classification=reply",stdout);
            ++counts->reply;
        }
    } else if (n==-2) {
        fputs(" classification=refused",stdout);
        ++counts->refused;
    } else if (n==-3) {
        fputs(" classification=timeout-or-unmatched",stdout);
        ++counts->timeout;
    } else {
        fputs(" classification=link-lost",stdout);
        ++counts->lost;
    }
    putchar('\n');
    fflush(stdout);
    return n;
}

static int find_s55_swfl(const unsigned char *reply, int n, unsigned char swfl[8]) {
    static const unsigned char supported[]={0x08,0x00,0x00,0x40,0x01,0x1e,0x00,0x01};
    if (n<3+(int)sizeof supported) return 0;
    for (int i=3;i+(int)sizeof supported<=n;++i) {
        if (!memcmp(reply+i,supported,sizeof supported)) {
            memcpy(swfl,reply+i,sizeof supported);
            return 1;
        }
    }
    return 0;
}

static int run_logger(unsigned rounds, unsigned interval_ms) {
    static const unsigned char gauge_req[]={0x22,0x42,0x01}, gauge_ack[]={0x62,0x42,0x01};
    static const unsigned char rpm_req[]={0x01,0x0c}, rpm_ack[]={0x41,0x0c};
    static const unsigned char software_req[]={0x22,0xf1,0x01}, software_ack[]={0x62,0xf1,0x01};
    static const unsigned char signature_ack[]={0x71,0x01,0x02,0x05};
    struct request_counts counts={0,0,0,0,0};
    struct diag_link_cfg cfg={0,6801,DIAG_MOST,DIAG_ONESHOT,"p3-contention",0};
    struct diag_link link;
    unsigned char reply[REPLY_CAP];
    int rc=1;

    diag_link_signals();
    diag_link_init(&link,&cfg);
    printf("MOST contention logger: rounds=%u interval_ms=%u read_only=yes\n",rounds,interval_ms);
    fflush(stdout);
    if (!diag_link_reserve_oneshot(&link)) {
        printf("logger_error=diagnostic-lease result=%d errno=%d\n",-1,errno);
        goto done;
    }
    if (!diag_link_up(&link)) {
        puts("logger_error=most-tunnel-unavailable");
        goto done;
    }
    for (unsigned round=1;round<=rounds && diag_running;++round) {
        unsigned char swfl[8];
        int software_n;
        printf("round=%u mono_ms=%llu\n",round,(unsigned long long)bd_mono_ms());
        logged_request(&link,"gauge-did-4201",gauge_req,sizeof gauge_req,
                       gauge_ack,sizeof gauge_ack,reply,sizeof reply,&counts);
        if (!diag_running || diag_link_lost(&link)) break;
        logged_request(&link,"obd-rpm-010c",rpm_req,sizeof rpm_req,
                       rpm_ack,sizeof rpm_ack,reply,sizeof reply,&counts);
        if (!diag_running || diag_link_lost(&link)) break;
        software_n=logged_request(&link,"s55-software-f101",software_req,sizeof software_req,
                                  software_ack,sizeof software_ack,reply,sizeof reply,&counts);
        if (software_n>=0 && find_s55_swfl(reply,software_n,swfl)) {
            unsigned char signature_req[12]={0x31,0x01,0x02,0x05};
            memcpy(signature_req+4,swfl,sizeof swfl);
            logged_request(&link,"s55-signature-0205",signature_req,sizeof signature_req,
                           signature_ack,sizeof signature_ack,reply,sizeof reply,&counts);
        } else {
            printf("mono_ms=%llu request=s55-signature-0205 classification=skipped-no-verified-swfl\n",
                   (unsigned long long)bd_mono_ms());
        }
        if (round<rounds && diag_running && !diag_link_lost(&link)) wait_ms(interval_ms);
    }
    rc=counts.reply ? 0 : 1;
done:
    printf("summary replies=%u refused=%u timeout_or_unmatched=%u lost=%u invalid=%u\n",
           counts.reply,counts.refused,counts.timeout,counts.lost,counts.invalid);
    puts("Logger complete. No control writes were sent.");
    fflush(stdout);
    diag_link_close(&link);
    return rc;
}

static int label_ok(const char *label) {
    size_t n;
    if (!label || !(n=strlen(label)) || n>32) return 0;
    for (size_t i=0;i<n;++i)
        if (!isalnum((unsigned char)label[i]) && label[i]!='-' && label[i]!='_') return 0;
    return 1;
}

static int paths(const char *label, char *log_path, size_t log_size,
                 char *status_path, size_t status_size) {
    int a=snprintf(log_path,log_size,"/tmp/most-contention-%s.log",label);
    int b=snprintf(status_path,status_size,"/tmp/most-contention-%s.status",label);
    return a>0 && b>0 && (size_t)a<log_size && (size_t)b<status_size;
}

static void status_file(const char *path, const char *state, int exit_code) {
    FILE *f=fopen(path,"w");
    if (!f) return;
    if (exit_code>=0) fprintf(f,"%s exit=%d\n",state,exit_code);
    else fprintf(f,"%s\n",state);
    fclose(f);
}

static int schedule_logger(unsigned delay, unsigned rounds, unsigned interval_ms, const char *label) {
    char log_path[96], status_path[96];
    pid_t pid;
    if (!label_ok(label) || !paths(label,log_path,sizeof log_path,status_path,sizeof status_path)) {
        fputs("Invalid label. Use 1-32 letters, numbers, '-' or '_'.\n",stderr);
        return 2;
    }
    umask(077);
    status_file(status_path,"scheduled",-1);
    pid=fork();
    if (pid<0) {
        status_file(status_path,"fork-failed",errno);
        return 1;
    }
    if (pid>0) {
        printf("Logger scheduled in %u seconds (pid %ld).\n",delay,(long)pid);
        printf("Log: %s\nStatus: %s\n",log_path,status_path);
        return 0;
    }
    if (setsid()<0) {
        status_file(status_path,"detach-failed",errno);
        _exit(125);
    }
    signal(SIGHUP,SIG_IGN);
    {
        int input=open("/dev/null",O_RDONLY);
        int output=open(log_path,O_WRONLY|O_CREAT|O_TRUNC,0600);
        if (input<0 || output<0 || dup2(input,STDIN_FILENO)<0 ||
            dup2(output,STDOUT_FILENO)<0 || dup2(output,STDERR_FILENO)<0) {
            status_file(status_path,"log-open-failed",errno);
            _exit(125);
        }
        if (input>STDERR_FILENO) close(input);
        if (output>STDERR_FILENO) close(output);
    }
    status_file(status_path,"waiting",-1);
    while (delay) delay=sleep(delay);
    status_file(status_path,"running",-1);
    {
        int result=run_logger(rounds,interval_ms);
        status_file(status_path,"complete",result);
        _exit(result);
    }
}

int main(int argc, char **argv) {
    if (argc==4 && !strcmp(argv[1],"--run"))
        return run_logger(number(argv[2],1,120),number(argv[3],1,10000));
    if (argc==6 && !strcmp(argv[1],"--schedule"))
        return schedule_logger(number(argv[2],1,900),number(argv[3],1,120),
                               number(argv[4],1,10000),argv[5]);
    fprintf(stderr,"Usage: %s --run ROUNDS INTERVAL_MS | --schedule DELAY_S ROUNDS INTERVAL_MS LABEL\n",argv[0]);
    return 2;
}
