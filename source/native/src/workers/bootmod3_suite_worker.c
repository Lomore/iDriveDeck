#define _POSIX_C_SOURCE 200809L
#include "gauge_core.h"
#include "diagnostic_lease.h"
#include "gauge_coexistence.h"
#include "diag_link.h"
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static unsigned number(const char *s, unsigned lo, unsigned hi) {
    char *end; unsigned long n = strtoul(s, &end, 10);
    if (!*s || *end || n < lo || n > hi) { fprintf(stderr, "Invalid number: %s\n", s); exit(2); }
    return (unsigned)n;
}


typedef struct diag_link *control_link;
static int exchange(control_link link, unsigned ecu, const unsigned char *uds, unsigned uds_size,
                    const unsigned char *prefix, unsigned prefix_size,
                    unsigned char *reply, unsigned reply_size, unsigned timeout_ms,
                    unsigned *negative) {
    return diag_link_request(link, ecu, uds, uds_size, prefix, prefix_size, reply, reply_size,
                             timeout_ms, negative);
}
#include <ctype.h>
#include "bm3_profiles.h"

enum { BM3_MARKER_SIZE = 255 };

/* Binary markers captured upstream on 64/80-byte MG1 layouts and the G87 S58. */
static int bm3_match(const unsigned char *marker) {
    unsigned i, end, hash=0, hashes=0, binary=0, s58=0;
    int matched=-1;
    if (!memcmp(marker,"BM3_",4)) {
        static const unsigned delimiters[]={68,84};
        for (i=0;i<sizeof delimiters/sizeof delimiters[0];++i) {
            unsigned p=delimiters[i];
            if (memcmp(marker+p,"~|~_",4)) continue;
            p+=4;
            while (p<BM3_MARKER_SIZE && marker[p]=='_') ++p;
            if (p<BM3_MARKER_SIZE && marker[p]=='#') {
                if (binary) return -1;
                hash=p;
                binary=1;
            }
        }
        if (!binary) {
            for (i=0;i<BM3_MARKER_SIZE;++i) if (marker[i]=='#') { hash=i; ++hashes; }
            s58=hashes==1 && hash==101 && marker[hash+15]=='_';
        }
    }
    if (binary || s58) {
        for (end=hash+1;end<BM3_MARKER_SIZE && marker[end];++end) {
            unsigned c=marker[end];
            if (!(c>='A' && c<='Z') && !(c>='0' && c<='9') && !(s58 && c=='_')) return -1;
        }
        if (end==BM3_MARKER_SIZE || (s58 && end<hash+16)) return -1;
        if (s58) {
            for (i=hash+1;i<hash+15;++i) if (marker[i]=='_') return -1;
        }
        for (i=0;i<sizeof profiles/sizeof profiles[0];++i) {
            size_t size=strlen(profiles[i].rom);
            if (s58 ? size!=9 : end-hash-1!=size+5) continue;
            if (memcmp(marker+hash+1,profiles[i].rom,size)) continue;
            if (matched>=0) return -1;
            matched=(int)i;
        }
        return matched;
    }
    for (i=0;i+5<=BM3_MARKER_SIZE;++i) if (!memcmp(marker+i,"BM3_R",5)) break;
    if (i+5>BM3_MARKER_SIZE) return -1;
    for (i=0;i<sizeof profiles/sizeof profiles[0];++i) {
        const size_t size=strlen(profiles[i].rom);
        for (unsigned j=0;j+size+1<=BM3_MARKER_SIZE;++j) {
            if (marker[j]!='#' || memcmp(marker+j+1,profiles[i].rom,size) ||
                (j+size+1<BM3_MARKER_SIZE && isalnum(marker[j+size+1]))) continue;
            if (matched>=0 && matched!=(int)i) return -1;
            matched=(int)i;
        }
    }
    return matched;
}

/*
 * Recognise the captured S55 MEVD17.2.G CustomROM marker.
 * Identification only: this does NOT select or authorise a control profile.
 * The input is the 255-byte marker following the RoutineControl header.
 */
static int bm3_s55_customrom_signature(const unsigned char *marker, size_t size) {
    static const char header[] = "#MEVD17.2.G________#C1#DST#BM3_";
    static const char divider[] = "~|~________#";
    static const char engine[] = "#500_S55_";

    if (!marker || size != BM3_MARKER_SIZE) return 0;

    return !memcmp(marker + 9, header, sizeof header - 1) &&
           !memcmp(marker + 104, divider, sizeof divider - 1) &&
           !memcmp(marker + 124, engine, sizeof engine - 1);
}

/*
 * Validate the captured S55 RoutineControl identification response.
 * Recognition alone does not authorise DME controls.
 */
static int bm3_s55_identify_reply(const unsigned char *reply, size_t size) {
    static const unsigned char prefix[] = {
        0x71, 0x01, 0x02, 0x05, 0xff
    };

    if (!reply || size != sizeof prefix + BM3_MARKER_SIZE)
        return 0;

    return !memcmp(reply, prefix, sizeof prefix) &&
           bm3_s55_customrom_signature(
               reply + sizeof prefix, BM3_MARKER_SIZE);
}

/*
 * Inspect a previously recorded identification reply.
 * No diagnostic connection or DME requests are performed.
 */
static int bm3_identify_recorded_reply(FILE *stream) {
    unsigned char reply[5 + BM3_MARKER_SIZE + 1];

    if (!stream) return 0;

    const size_t n = fread(reply, 1, sizeof reply, stream);
    if (ferror(stream)) return 0;

    return n == 5 + BM3_MARKER_SIZE &&
           bm3_s55_identify_reply(reply, n);
}

static int unsupported_marker_read(unsigned nrc) {
    return nrc==0x11 || nrc==0x12 || nrc==0x13 || nrc==0x31 || nrc==0x7e || nrc==0x7f;
}

static void copy_marker_address(volatile unsigned char *field, const unsigned char *address) {
    /* These packet fields may be unaligned on QNX ARM. Keep the stores byte-wide. */
    for (unsigned i=0; i<4; ++i) field[i]=address[i];
}


enum s55_profile_result {
    S55_NOT_CANDIDATE = -1,
    S55_TRANSPORT_FAILURE = -2,
    S55_REQUEST_REFUSED = -3,
    S55_INVALID_RESPONSE = -4
};

struct s55_profile_status {
    const char *stage;
    int result;
    unsigned negative;
    int candidate;
};

static int s55_failure(int result, struct s55_profile_status *status,
                       const char *stage, int exchange_result, unsigned negative) {
    if (status) {
        status->stage=stage;
        status->result=exchange_result;
        status->negative=negative;
    }
    fprintf(stderr,"[BM3] S55 %s: result=%d NRC=%02X\n",stage,exchange_result,negative);
    return result;
}

/*
 * S55 MEVD17.2.G identification, limited to the exact SWFL element and
 * CustomROM signature captured from the development vehicle. Unknown software
 * and every uncertain response fail closed.
 */
static int bm3_s55_profile(control_link link, int allow_most, struct s55_profile_status *status) {
    /* Callers must explicitly opt into the vehicle-validated S55 MOST profile. */
    if (status) memset(status,0,sizeof *status);
    if (diag_link_on_most(link) && !allow_most) return S55_NOT_CANDIDATE;
    static const unsigned char software_req[] = {0x22, 0xf1, 0x01};
    static const unsigned char software_ack[] = {0x62, 0xf1, 0x01};
    static const unsigned char supported_swfl[] = {
        0x08, 0x00, 0x00, 0x40, 0x01, 0x1e, 0x00, 0x01
    };
    static const unsigned char routine_ack[] = {
        0x71, 0x01, 0x02, 0x05
    };

    unsigned char reply[512];
    unsigned negative = 0;

    int n = exchange(link, 0x12, software_req, sizeof software_req,
                     software_ack, sizeof software_ack,
                     reply, sizeof reply, 1600, &negative);

    if (n < 0) {
        if (n == -2 && unsupported_marker_read(negative))
            return s55_failure(S55_NOT_CANDIDATE,status,"software-info",n,negative);
        return s55_failure(n == -2 ? S55_REQUEST_REFUSED : S55_TRANSPORT_FAILURE,
                           status,"software-info",n,negative);
    }
    if (n < 3 + (int)sizeof supported_swfl)
        return s55_failure(S55_INVALID_RESPONSE,status,"software-info",n,0);

    size_t element = (size_t)n;

    for (size_t i = 3; i + sizeof supported_swfl <= (size_t)n; ++i) {
        if (!memcmp(reply + i, supported_swfl, sizeof supported_swfl)) {
            element = i;
            break;
        }
    }

    if (element == (size_t)n)
        return s55_failure(S55_NOT_CANDIDATE,status,"software-match",n,0);
    if (status) status->candidate=1;

    unsigned char routine_req[4 + sizeof supported_swfl] = {
        0x31, 0x01, 0x02, 0x05
    };

    memcpy(routine_req + 4, reply + element, sizeof supported_swfl);

    negative = 0;
    n = exchange(link, 0x12, routine_req, sizeof routine_req,
                 routine_ack, sizeof routine_ack,
                 reply, sizeof reply, 1600, &negative);

    if (n < 0)
        return s55_failure(n == -2 ? S55_REQUEST_REFUSED : S55_TRANSPORT_FAILURE,
                           status,"signature",n,negative);
    if (!bm3_s55_identify_reply(reply, (size_t)n))
        return s55_failure(S55_INVALID_RESPONSE,status,"signature",n,0);

    /*
     * Both existing profiles have the same control addresses.
     * Select 020000, verified against the captured S55 commands.
     */
    for (size_t i = 0; i < sizeof profiles / sizeof profiles[0]; ++i) {
        if (!strcmp(profiles[i].rom, "020000")) {
            fprintf(stderr, "[BM3] S55 CustomROM signature verified.\n");
            return (int)i;
        }
    }

    return s55_failure(S55_INVALID_RESPONSE,status,"profile-table",0,0);
}

static void report_s55_failure(const struct s55_profile_status *status) {
    const char *stage=status && status->stage ? status->stage : "identification";
    if (status && status->result == -2)
        printf("S55 CustomROM identification refused during %s (NRC %02X). Controls disabled.\n",
               stage,status->negative);
    else if (status && status->result >= 0)
        printf("S55 CustomROM %s response was invalid. Controls disabled.\n",stage);
    else
        printf("S55 CustomROM identification temporarily unavailable during %s. Controls disabled.\n",
               stage);
}

/* These locations are shared with EntryNav Bootmod3 Suite for automatic ROM lookup. */
static int bm3_profile(control_link link, int allow_s55_most, int *s55_profile) {
    static const unsigned char addresses[][4]={
        {0x80,0x7f,0xfe,0x50},{0x09,0x77,0xfe,0x4c},
        {0x80,0x1f,0xfd,0xac},{0x80,0x05,0xfe,0x1e},
    };
    static const unsigned char clear[]={0x2c,3,0xf3,1}, cleared[]={0x6c,3,0xf3,1};
    static const unsigned char defined[]={0x6c,2,0xf3,1}, read[]={0x22,0xf3,1}, prefix[]={0x62,0xf3,1};
    static const unsigned char direct_ack[]={0x63};
    unsigned char reply[512];
    int s55_checked=0;
    if (s55_profile) *s55_profile=0;
    if (diag_link_on_most(link) && allow_s55_most) {
        struct s55_profile_status status;
        int s55=bm3_s55_profile(link,1,&status);
        const int s55_candidate=status.candidate;
        if (s55>=0) {
            if (s55_profile) *s55_profile=1;
            return s55;
        }
        if (s55_candidate &&
            (s55==S55_TRANSPORT_FAILURE || s55==S55_REQUEST_REFUSED)) {
            fputs("[BM3] retrying S55 identification after shared MOST cooldown\n",stderr);
            s55=bm3_s55_profile(link,1,&status);
            if (s55>=0) {
                if (s55_profile) *s55_profile=1;
                return s55;
            }
        }
        if (s55_candidate) {
            report_s55_failure(&status);
            return -1;
        }
        /* A conclusive software mismatch belongs to another platform. A
         * transport failure before that point gets one retry after the legacy
         * B58/S58 scan, preserving their established detection priority. */
        s55_checked=s55==S55_NOT_CANDIDATE;
    }
    for (unsigned i=0;i<sizeof addresses/sizeof addresses[0] && diag_running;++i) {
        unsigned char define[]={0x2c,2,0xf3,1,0x24,0,0,0,0,0,BM3_MARKER_SIZE};
        unsigned char direct[]={0x23,0x14,0,0,0,0,BM3_MARKER_SIZE};
        unsigned negative, offset=3;
        fprintf(stderr,"[BM3] address %u: %02X%02X%02X%02X\n",
                i+1,addresses[i][0],addresses[i][1],addresses[i][2],addresses[i][3]);
        copy_marker_address(define+5,addresses[i]);
        copy_marker_address(direct+2,addresses[i]);
        // Defining F301 again appends data unless the previous range is cleared.
        int n=exchange(link,0x12,clear,sizeof clear,cleared,sizeof cleared,reply,sizeof reply,1600,&negative);
        fprintf(stderr,"[BM3] clear: result=%d NRC=%02X\n",n,negative);
        if (n>=4) {
            n=exchange(link,0x12,define,sizeof define,defined,sizeof defined,reply,sizeof reply,1600,&negative);
            fprintf(stderr,"[BM3] define: result=%d NRC=%02X\n",n,negative);
        }
        if (n>=4) {
            n=exchange(link,0x12,read,sizeof read,prefix,sizeof prefix,reply,sizeof reply,1600,&negative);
            fprintf(stderr,"[BM3] DID read: result=%d NRC=%02X\n",n,negative);
        }
        if (n==-2 && unsupported_marker_read(negative)) {
            offset=1;
            n=exchange(link,0x12,direct,sizeof direct,direct_ack,sizeof direct_ack,reply,sizeof reply,1600,&negative);
            fprintf(stderr,"[BM3] direct read: result=%d NRC=%02X\n",n,negative);
        }
        if (n==-2 && unsupported_marker_read(negative)) continue;
        if (n==-3) {
            fprintf(stderr, "[BM3] request failed but MOST link retained; trying next address\n");
            continue;
        }
        if (n<0) {
            if (n==-2) printf("CustomROM identification refused (NRC %02X).\n",negative);
            else puts("No Bootmod3 CustomROM identification reply.");
            return -1;
        }
        if (n==(int)(offset+BM3_MARKER_SIZE)) {
            const int matched=bm3_match(reply+offset);
            if (matched>=0) return matched;
        }
    }
    if (diag_running && !s55_checked) {
        struct s55_profile_status status;
        const int s55 = bm3_s55_profile(link, allow_s55_most,&status);
        if (s55 >= 0) {
            if (s55_profile) *s55_profile=1;
            return s55;
        }
        if (s55 != S55_NOT_CANDIDATE) {
            report_s55_failure(&status);
            return -1;
        }
    }

    puts("This Bootmod3 CustomROM is outside the supported profile list.");
    return -1;
}

static int write_memory(control_link fd, unsigned char sid, const unsigned char *address,
                       const unsigned char *bytes, unsigned size) {
    const unsigned char ack[]={ (unsigned char)(sid+0x40),0x3d };
    unsigned char reply[64];
    unsigned offset=0;
    const unsigned chunk_max=diag_link_on_most(fd) ? 9u : 24u;
    while (offset<size) {
        unsigned char req[31]={sid,0x14,0,0,0,0,0};
        unsigned negative;
        const unsigned chunk=size-offset<chunk_max ? size-offset : chunk_max;
        uint32_t at=((uint32_t)address[0]<<24)|((uint32_t)address[1]<<16)|
                    ((uint32_t)address[2]<<8)|address[3];
        at+=offset;
        req[2]=(unsigned char)(at>>24); req[3]=(unsigned char)(at>>16);
        req[4]=(unsigned char)(at>>8); req[5]=(unsigned char)at;
        req[6]=(unsigned char)chunk;
        memcpy(req+7,bytes+offset,chunk);
        if (exchange(fd,0x12,req,7+chunk,ack,sid==0x3e?2:1,
                     reply,sizeof reply,1600,&negative)<=0) return 0;
        offset+=chunk;
    }
    return size!=0;
}

static int verify_memory(control_link fd, const unsigned char *address, const unsigned char *bytes, unsigned size) {
    const unsigned char req[]={0x23,0x14,address[0],address[1],address[2],address[3],(unsigned char)size};
    const unsigned char ack[]={0x63};
    unsigned char reply[32];
    unsigned negative;
    return exchange(fd,0x12,req,sizeof req,ack,sizeof ack,reply,sizeof reply,1600,&negative)==(int)size+1
           && !memcmp(reply+1,bytes,size);
}

/* Return the displayed slot (1–4), or zero when the ECU cannot report it. */
static unsigned current_map(control_link fd, const unsigned char *address, unsigned *negative) {
    const unsigned char req[]={0x23,0x14,address[0],address[1],address[2],address[3],1};
    const unsigned char ack[]={0x63};
    unsigned char reply[8];
    *negative=0;
    int n=exchange(fd,0x12,req,sizeof req,ack,sizeof ack,reply,sizeof reply,1600,negative);
    return n==2 && reply[1]<=3 ? (unsigned)reply[1]+1 : 0;
}

static int read_memory(control_link fd, const unsigned char *address, unsigned size,
                       unsigned char *bytes, unsigned *negative) {
    const unsigned char req[]={0x23,0x14,address[0],address[1],address[2],address[3],(unsigned char)size};
    const unsigned char ack[]={0x63};
    unsigned char reply[256];
    const int n=exchange(fd,0x12,req,sizeof req,ack,sizeof ack,reply,sizeof reply,1600,negative);
    if (!size || size>255 || n!=(int)size+1) return 0;
    memcpy(bytes,reply+1,size);
    return 1;
}

static void print_hex(const unsigned char *bytes, unsigned size) {
    for (unsigned i=0;i<size;++i) printf("%02X",bytes[i]);
}

static void control(control_link fd, const char *mode, unsigned value) {
    unsigned char reply[512];
    unsigned negative;
    int n;
    // These two requests have no ROM-dependent addresses.
    if (!strcmp(mode,"--flap")) {
        const unsigned char req[]={0x2f,0x60,0xfd,value?3:0,value==1?0x14:0x23,value==1?0xfe:0x28};
        const unsigned char ack[]={0x6f,0x60,0xfd,req[3]};
        n=exchange(fd,0x12,req,value?6:4,ack,sizeof ack,reply,sizeof reply,1600,&negative);
        /* S55 (MEVD17.2.G) rejects the 6-byte override. Upstream issue #42 captured these
           8-byte forms being acknowledged on an F80 M3; valve position was not verified. */
        if (value && n==-2 && (negative==0x13 || negative==0x31)) {
            const unsigned char wide[]={0x2f,0x60,0xfd,3,value==1?0x14:0xeb,value==1?0x7a:0x85,0xfa,0xff};
            n=exchange(fd,0x12,wide,sizeof wide,ack,sizeof ack,reply,sizeof reply,1600,&negative);
        }
        if (n>=4) puts("Exhaust flap request accepted by DME.");
        else puts("Exhaust flap request could not be confirmed.");
        return;
    }
    if (!strcmp(mode,"--sound")) {
        const unsigned char req[]={0x2e,0x5f,0xfd,value?0:1}, ack[]={0x6e,0x5f,0xfd};
        n=exchange(fd,0x12,req,sizeof req,ack,sizeof ack,reply,sizeof reply,1600,&negative);
        if (n>=3) puts("Active Sound request accepted by DME.");
        else puts("Active Sound request could not be confirmed.");
        return;
    }
    if (!strcmp(mode, "--software-info")) {
        const unsigned char req[] = {0x22, 0xf1, 0x01};
        const unsigned char ack[] = {0x62, 0xf1, 0x01};
        negative = 0;
        n = exchange(fd, 0x12, req, sizeof req,
                     ack, sizeof ack, reply, sizeof reply,
                     1600, &negative);

        if (n > 3) {
            printf("DME F101 data (%d bytes): ", n - 3);
            for (int i = 3; i < n; ++i)
                printf("%02X", reply[i]);
            putchar('\n');
        } else if (n == -2) {
            printf("DME F101 read refused (NRC %02X).\n", negative);
        } else {
            puts("DME F101 read unavailable.");
        }
        return;
    }
    int s55_profile=0;
    const int profile=bm3_profile(fd,1,&s55_profile);
    if (profile<0) return;
    if (diag_link_on_most(fd) && !s55_profile &&
        (!strcmp(mode,"--burbles") || !strcmp(mode,"--burble-status"))) {
        puts("Burble presets require the HSFZ gateway.");
        return;
    }
    if (!strcmp(mode,"--current-map")) {
        unsigned actual=current_map(fd,profiles[profile].map,&negative);
        if (actual) printf("Current map: %u\n",actual);
        else if (negative) printf("Current map read refused (NRC %02X).\n",negative);
        else puts("Current map unavailable.");
    } else if (!strcmp(mode,"--burble-status")) {
        unsigned char enabled, timing[24];
        unsigned enable_negative=0, timing_negative=0;
        const int enable_ok=read_memory(fd,profiles[profile].enable,1,&enabled,&enable_negative);
        const int timing_ok=read_memory(fd,profiles[profile].timing,sizeof timing,timing,&timing_negative);
        if (enable_ok && timing_ok) {
            printf("Burble status: %s; timing raw: ",enabled ? "enabled" : "disabled");
            print_hex(timing,sizeof timing);
            putchar('\n');
        } else if (enable_negative || timing_negative) {
            printf("Burble status read refused (NRC %02X).\n",
                   enable_negative ? enable_negative : timing_negative);
        } else puts("Burble status unavailable.");
    } else if (!strcmp(mode,"--map") && value>=1 && value<=4) {
        const unsigned char *address=profiles[profile].map;
        const unsigned char command[]={ (unsigned char)(value-1),1 };
        int accepted=write_memory(fd,profiles[profile].sid,address,command,sizeof command);
        unsigned actual=current_map(fd,address,&negative);
        if (accepted && actual==value) printf("Map %u verified by DME readback.\n",actual);
        else if (actual) printf("Map %u change unconfirmed. Current map: %u.\n",value,actual);
        else puts("Map change unconfirmed. Current map unavailable.");
    } else if (!strcmp(mode,"--burbles") && value<=3) {
        const unsigned char sid=profiles[profile].sid;
        const unsigned char *enable=profiles[profile].enable, *timing=profiles[profile].timing;
        const unsigned factor=profiles[profile].factor;
        const unsigned char enabled=value!=0;
        unsigned char table[24], original_table[24], original_enabled=0;
        int have_original=0;
        if ((!enable[0] && !enable[1] && !enable[2] && !enable[3]) ||
            (!timing[0] && !timing[1] && !timing[2] && !timing[3]) || !factor || 12*factor>127) {
            puts("Burble preset unavailable for this ROM.");
            return;
        }
        memset(table,(unsigned char)(0u-value*4*factor),sizeof table);
        if (diag_link_on_most(fd) && s55_profile) {
            unsigned enable_negative=0, timing_negative=0;
            have_original=read_memory(fd,enable,1,&original_enabled,&enable_negative) &&
                          read_memory(fd,timing,sizeof original_table,original_table,&timing_negative);
            if (!have_original) {
                puts("Burble request cancelled: current DME values could not be saved.");
                return;
            }
        }
        if ((!value && !write_memory(fd,sid,enable,&enabled,1)) ||
            !write_memory(fd,sid,timing,table,sizeof table) ||
            (value && !write_memory(fd,sid,enable,&enabled,1)) ||
            !verify_memory(fd,timing,table,sizeof table) || !verify_memory(fd,enable,&enabled,1)) {
            if (have_original &&
                write_memory(fd,sid,timing,original_table,sizeof original_table) &&
                write_memory(fd,sid,enable,&original_enabled,1) &&
                verify_memory(fd,timing,original_table,sizeof original_table) &&
                verify_memory(fd,enable,&original_enabled,1)) {
                puts("Burble request failed; previous DME values restored.");
                return;
            }
            puts("Burble request incomplete or unconfirmed.");
            return;
        }
        if (value) printf("Burble preset %u verified by DME readback.\n",value*4);
        else puts("Burbles off, verified by DME readback.");
    }
}

static int probe_s55_most(int probe_mode) {
    struct diag_link link;
    struct diag_link_cfg cfg;
    int profile = -1;
    int success = 0;

    diag_link_signals();
    memset(&cfg, 0, sizeof cfg);
    cfg.transport = DIAG_MOST;
    cfg.kind = DIAG_ONESHOT;
    cfg.dsi_name = "bootmod3-s55-probe";
    diag_link_init(&link, &cfg);

    if (!diag_link_reserve_oneshot(&link)) {
        puts("Diagnostics busy. Try again.");
    } else if (!diag_link_up(&link)) {
        puts("MOST diagnostic tunnel unavailable.");
    } else {
        struct s55_profile_status status;
        profile = bm3_s55_profile(&link,1,&status);
        if (profile < 0) {
            if (profile == S55_NOT_CANDIDATE)
                puts("S55 software profile was not detected over MOST. No controls were sent.");
            else report_s55_failure(&status);
        } else if (probe_mode == 0) {
            puts("S55 CustomROM signature verified over MOST (read-only probe). No controls were sent.");
            success = 1;
        } else if (probe_mode == 1) {
            unsigned negative = 0;
            const unsigned actual = current_map(&link, profiles[profile].map, &negative);
            if (actual) {
                printf("S55 MOST current map: %u (read-only probe). No controls were sent.\n", actual);
                success = 1;
            } else if (negative) {
                printf("S55 current-map read refused over MOST (NRC %02X). No controls were sent.\n",
                       negative);
            } else {
                puts("S55 current map was unavailable over MOST. No controls were sent.");
            }
        } else {
            unsigned negative = 0;
            unsigned char enable[1], timing[24], reply[512];
            const unsigned actual = current_map(&link, profiles[profile].map, &negative);
            int map_ok = actual != 0;
            int enable_ok, timing_ok;

            if (map_ok) printf("S55 MOST current map: %u\n",actual);
            else if (negative) printf("S55 current-map read refused over MOST (NRC %02X).\n",negative);
            else puts("S55 current map unavailable over MOST.");

            negative = 0;
            enable_ok = read_memory(&link,profiles[profile].enable,sizeof enable,enable,&negative);
            if (enable_ok) { fputs("S55 burble enable raw: ",stdout); print_hex(enable,sizeof enable); putchar('\n'); }
            else if (negative) printf("S55 burble enable read refused (NRC %02X).\n",negative);
            else puts("S55 burble enable read unavailable.");

            negative = 0;
            timing_ok = read_memory(&link,profiles[profile].timing,sizeof timing,timing,&negative);
            if (timing_ok) { fputs("S55 burble timing raw: ",stdout); print_hex(timing,sizeof timing); putchar('\n'); }
            else if (negative) printf("S55 burble timing read refused (NRC %02X).\n",negative);
            else puts("S55 burble timing read unavailable.");

            for (unsigned sample=1;sample<=8 && diag_running;++sample) {
                static const unsigned char req[]={0x22,0x58,0x89}, ack[]={0x62,0x58,0x89};
                double lambda;
                negative=0;
                const int n=exchange(&link,0x12,req,sizeof req,ack,sizeof ack,
                                     reply,sizeof reply,1600,&negative);
                printf("AFR sample %u: ",sample);
                if (n>=3) {
                    print_hex(reply+3,(unsigned)n-3);
                    if (bd_decode_did(0x5889,reply+3,(size_t)n-3,&lambda))
                        printf(" lambda=%.4f gasoline_AFR=%.2f",lambda,lambda*14.7);
                    else fputs(" outside-current-decoder-range",stdout);
                    putchar('\n');
                } else if (n==-2) printf("refused NRC %02X\n",negative);
                else puts("unavailable");
                poll(0,0,200);
            }

            {
                static const unsigned char req[]={0x19,0x02,0xAF}, ack[]={0x59,0x02};
                negative=0;
                const int n=exchange(&link,0x12,req,sizeof req,ack,sizeof ack,
                                     reply,sizeof reply,1800,&negative);
                if (n>=3) printf("Engine fault response: %d bytes, status mask %02X\n",n,reply[2]);
                else if (n==-2) printf("Engine fault read refused (NRC %02X).\n",negative);
                else puts("Engine fault read unavailable.");
            }

            puts("Survey complete. No control writes were sent.");
            success = map_ok && enable_ok && timing_ok;
        }
    }

    diag_link_close(&link);
    return success ? 0 : 1;
}

int main(int argc,char **argv) {
    unsigned value, port=6801;
    if (argc == 2 && !strcmp(argv[1], "--probe-s55-most"))
        return probe_s55_most(0);
    if (argc == 2 && !strcmp(argv[1], "--probe-s55-most-current-map"))
        return probe_s55_most(1);
    if (argc == 2 && !strcmp(argv[1], "--probe-s55-most-survey"))
        return probe_s55_most(2);
    if (argc == 2 && !strcmp(argv[1], "--identify-recorded")) {
        if (bm3_identify_recorded_reply(stdin)) {
            puts("S55 CustomROM signature detected. "
                 "Control profile unverified; "
                 "ROM-dependent controls not authorised.");
            return 0;
        }
        puts("Recorded identification response unsupported. "
             "No control profile authorised.");
        return 1;
    }
    if (argc<5 || strcmp(argv[1],"--host")) return 2;
    for (int i=5;i<argc;i+=2) {
        if (i+1>=argc) return 2;
        if (!strcmp(argv[i],"--port")) port=number(argv[i+1],1,65535);
        else return 2;
    }
    if (strcmp(argv[3],"--software-info") && strcmp(argv[3],"--current-map") && strcmp(argv[3],"--burble-status") && strcmp(argv[3],"--map") && strcmp(argv[3],"--flap") && strcmp(argv[3],"--sound") && strcmp(argv[3],"--burbles")) return 2;
    value=number(argv[4],0,!strcmp(argv[3],"--map") ? 4 : !strcmp(argv[3],"--flap") ? 2 : !strcmp(argv[3],"--burbles") ? 3 : 1);
    if (!strcmp(argv[3],"--map") && !value) return 2;
    if (!strcmp(argv[3],"--software-info") && value != 0) return 2;
    if (!strcmp(argv[3],"--burble-status") && value != 0) return 2;
    struct diag_link link;
    struct diag_link_cfg cfg;
    diag_link_signals();
    memset(&cfg, 0, sizeof cfg);
    cfg.host = argv[2];
    cfg.port = port;
    cfg.transport = !strcmp(argv[3], "--software-info") ? DIAG_HSFZ : DIAG_AUTO;
    cfg.kind = DIAG_ONESHOT;
    cfg.dsi_name = "bootmod3";
    diag_link_init(&link, &cfg);
    if (!diag_link_reserve_oneshot(&link)) {
        puts("Diagnostics busy. Try again.");
        return 0;
    }
    if (diag_link_up(&link)) control(&link, argv[3], value);
    else puts("Diagnostic gateway unavailable.");
    diag_link_close(&link);
    return 0;
}
