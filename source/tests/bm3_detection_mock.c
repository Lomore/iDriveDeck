#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>

volatile sig_atomic_t diag_running = 1;

#define main original_worker_main
#define diag_link_request mock_request
#define diag_link_on_most mock_on_most
#include "../native/src/workers/bootmod3_suite_worker.c"
#undef diag_link_request
#undef diag_link_on_most
#undef main

static int scenario, address, requests, direct_reads;

int mock_on_most(const struct diag_link *link)
{
    (void)link;
    return scenario == 21;
}

int mock_request(struct diag_link *link, unsigned ecu,
                 const unsigned char *uds, unsigned size,
                 const unsigned char *prefix, unsigned prefix_size,
                 unsigned char *reply, unsigned capacity,
                 unsigned timeout, unsigned *negative)
{
    (void)link; (void)ecu; (void)size;
    (void)prefix; (void)prefix_size;
    (void)capacity; (void)timeout;

    ++requests;
    *negative = 0;
    if (scenario == 8) {
        static const unsigned char expected[] = {0x22, 0xf1, 0x01};
        static const unsigned char response[] = {0x62, 0xf1, 0x01, 0x42};
        assert(ecu == 0x12);
        assert(size == sizeof expected);
        assert(!memcmp(uds, expected, sizeof expected));
        assert(prefix_size == 3);
        assert(!memcmp(prefix, response, 3));
        assert(capacity >= sizeof response);
        memcpy(reply, response, sizeof response);
        return sizeof response;
    }



    /* Simulated live S55 identification, scenarios 16–20. */
    if (scenario >= 16 && size == 3 &&
        uds[0] == 0x22 && uds[1] == 0xf1 && uds[2] == 0x01) {
        unsigned char data[] = {
            0x62, 0xf1, 0x01, 0x00,
            0x08, 0x00, 0x00, 0x40, 0x01, 0x1e, 0x00, 0x01
        };
        assert(capacity >= sizeof data);
        if (scenario == 17) data[4] = 0x09;
        memcpy(reply, data, sizeof data);
        return sizeof data;
    }

    if (scenario >= 16 && uds[0] == 0x31) {
        static const unsigned char expected[] = {
            0x31, 0x01, 0x02, 0x05,
            0x08, 0x00, 0x00, 0x40, 0x01, 0x1e, 0x00, 0x01
        };
        assert(size == sizeof expected);
        assert(!memcmp(uds, expected, sizeof expected));
        assert(capacity >= 260);

        if (scenario == 19) {
            *negative = 0x31;
            return -2;
        }

        memset(reply, 0, 260);
        const unsigned char header[] = {0x71, 0x01, 0x02, 0x05, 0xff};
        memcpy(reply, header, sizeof header);

        const char signature[] = "#MEVD17.2.G________#C1#DST#BM3_";
        const char divider[] = "~|~________#";
        const char engine[] = "#500_S55_";

        memcpy(reply + 5 + 9, signature, sizeof signature - 1);
        memcpy(reply + 5 + 104, divider, sizeof divider - 1);
        memcpy(reply + 5 + 124, engine, sizeof engine - 1);

        if (scenario == 18) reply[5 + 124] = 'X';
        if (scenario == 20) return 259;
        return 260;
    }

    if (uds[0] == 0x2c && uds[1] == 3) {
        ++address;
        if (scenario == 1 && address == 1) return -3;
        if (scenario == 2 && address == 1) return -1;
        return 4;
    }

    if (uds[0] == 0x2c && uds[1] == 2) {
        if ((scenario == 3 || scenario == 6) && address == 1) {
            *negative = 0x13;
            return -2;
        }
        if (scenario == 7 || scenario >= 16) {
            *negative = 0x31;
            return -2;
        }
        if (scenario == 4 && address == 1) return -3;
        return 4;
    }

    if (uds[0] == 0x22 || uds[0] == 0x23) {
        int offset = uds[0] == 0x22 ? 3 : 1;
        if (offset == 1) ++direct_reads;
        if (scenario == 5 && address == 1 && uds[0] == 0x22) return -3;
        if (scenario == 6 && address == 1 && uds[0] == 0x23) return -3;

        if (scenario == 7 || scenario >= 16) {
            memset(reply, 0xff, 255 + offset);
            reply[0] = 0x63;
            return 255 + offset;
        }

        memset(reply, 0, 255 + offset);
        memcpy(reply + offset, "BM3_R\0marker #020000", 20);
        return 255 + offset;
    }

    assert(!"Unexpected diagnostic request");
    return -1;
}

static void check(int test, int expected, int expected_address)
{
    scenario = test;
    address = requests = direct_reads = 0;

    int result = bm3_profile((control_link)1);

    assert(result == expected);
    assert(address == expected_address);

    printf("Test %d PASS: profile=%d, addresses=%d, requests=%d\n",
           test + 1, result, address, requests);
}

static int offline_replay(const unsigned char *data, size_t size)
{
    FILE *f = tmpfile();
    assert(f);
    assert(fwrite(data, 1, size, f) == size);
    rewind(f);

    int result = bm3_identify_recorded_reply(f);
    fclose(f);
    return result;
}

int main(void)
{
    check(0, 2, 1);   /* Normal recognition */
    check(1, 2, 2);   /* Recoverable MOST failure */
    check(2, -1, 1);  /* Genuine connection loss */
    check(3, 2, 1);   /* Direct-read fallback */

    check(4, 2, 2);   /* Define request failure */
    check(5, 2, 2);   /* DID read failure */
    check(6, 2, 2);   /* Direct read failure */

    check(7, -1, 4);  /* Captured S55 failure */
    assert(direct_reads == 4);
    assert(requests == 13);

    check(16, 2, 4);
    assert(requests == 14);
    puts("PASS: Valid S55 response selects profile 020000");

    check(17, -1, 4);
    assert(requests == 13);
    puts("PASS: Unsupported software identifier rejected");

    check(18, -1, 4);
    assert(requests == 14);
    puts("PASS: Invalid CustomROM signature rejected");

    check(19, -1, 4);
    assert(requests == 14);
    puts("PASS: RoutineControl refusal rejected");

    check(20, -1, 4);
    assert(requests == 14);
    puts("PASS: Truncated identification response rejected");

    check(21, -1, 4);
    assert(requests == 12);
    puts("PASS: S55 fallback skipped when using MOST");



    {
        unsigned char marker[BM3_MARKER_SIZE];
        memset(marker, 0xff, sizeof marker);
        const char signature[] = "#MEVD17.2.G________#C1#DST#BM3_";
        const char identity[] = "~|~________#6MC9ECCB#500_S55_BG2_EU6_DKG_239";
        memcpy(marker + 9, signature, sizeof signature - 1);
        memcpy(marker + 104, identity, sizeof identity - 1);

        assert(bm3_match(marker) == -1);
        assert(bm3_s55_customrom_signature(marker, sizeof marker));
        assert(!bm3_s55_customrom_signature(NULL, sizeof marker));
        assert(!bm3_s55_customrom_signature(marker, sizeof marker - 1));
        assert(!bm3_s55_customrom_signature(marker, sizeof marker + 1));
        marker[124] = 'X';
        assert(!bm3_s55_customrom_signature(marker, sizeof marker));

        puts("Test 9 PASS: S55 signature recognised, invalid inputs rejected, profile unverified");
    }


    {
        unsigned char marker[BM3_MARKER_SIZE] = {0};
        memcpy(marker, "BM3_", 4);
        memcpy(marker+68, "~|~_#F4C900001ABCDE",
               sizeof("~|~_#F4C900001ABCDE")-1);
        assert(strcmp(profiles[5].rom, "F4C900001") == 0);
        assert(bm3_match(marker) == 5);
        assert(!bm3_s55_customrom_signature(marker, sizeof marker));
        puts("Test 10 PASS: existing 64-byte binary layout");
    }
    {
        unsigned char marker[BM3_MARKER_SIZE] = {0};
        memcpy(marker, "BM3_", 4);
        memcpy(marker+84, "~|~_#F4C9G5700ABCDE",
               sizeof("~|~_#F4C9G5700ABCDE")-1);
        assert(strcmp(profiles[6].rom, "F4C9G5700") == 0);
        assert(bm3_match(marker) == 6);
        assert(!bm3_s55_customrom_signature(marker, sizeof marker));
        puts("Test 11 PASS: existing 80-byte binary layout");
    }
    {
        unsigned char marker[BM3_MARKER_SIZE] = {0};
        memcpy(marker, "BM3_R", 5);
        memcpy(marker+32, "#F4C900001",
               sizeof("#F4C900001")-1);
        assert(bm3_match(marker) == 5);
        assert(!bm3_s55_customrom_signature(marker, sizeof marker));
        puts("Test 12 PASS: existing legacy marker layout");
    }


    {
        unsigned char reply[5 + BM3_MARKER_SIZE] = {0};
        const unsigned char prefix[] = {
            0x71, 0x01, 0x02, 0x05, 0xff
        };

        memcpy(reply, prefix, sizeof prefix);
        memcpy(reply + 5 + 9,
               "#MEVD17.2.G________#C1#DST#BM3_", 32);
        memcpy(reply + 5 + 104, "~|~________#", 13);
        memcpy(reply + 5 + 124, "#500_S55_", 9);

        assert(bm3_s55_identify_reply(reply, sizeof reply));
        assert(!bm3_s55_identify_reply(NULL, sizeof reply));
        assert(!bm3_s55_identify_reply(reply, sizeof reply - 1));

        reply[4] = 0;
        assert(!bm3_s55_identify_reply(reply, sizeof reply));

        puts("Test 13 PASS: S55 response framing validated");
    }


    {
        unsigned char marker[BM3_MARKER_SIZE] = {0};
        memcpy(marker, "BM3_", 4);
        marker[101] = '#';
        memcpy(marker + 102, "F4C900001ABCDE_", 15);

        assert(bm3_match(marker) == 5);
        assert(!bm3_s55_customrom_signature(marker, sizeof marker));

        marker[116] = 'X';
        assert(bm3_match(marker) == -1);

        marker[116] = '_';
        marker[50] = '#';
        assert(bm3_match(marker) == -1);

        puts("Test 14 PASS: S58 marker layout and malformed responses");
    }


    {
        unsigned char reply[5 + BM3_MARKER_SIZE] = {0};
        const unsigned char prefix[] = {
            0x71, 0x01, 0x02, 0x05, 0xff
        };

        memcpy(reply, prefix, sizeof prefix);
        memcpy(reply + 5 + 9,
               "#MEVD17.2.G________#C1#DST#BM3_", 32);
        memcpy(reply + 5 + 104, "~|~________#", 13);
        memcpy(reply + 5 + 124, "#500_S55_", 9);

        assert(offline_replay(reply, sizeof reply));
        assert(!offline_replay(reply, sizeof reply - 1));

        reply[0] = 0x70;
        assert(!offline_replay(reply, sizeof reply));
        reply[0] = 0x71;

        unsigned char oversized[sizeof reply + 1];
        memcpy(oversized, reply, sizeof reply);
        oversized[sizeof reply] = 0;
        assert(!offline_replay(oversized, sizeof oversized));

        puts("Test 15 PASS: recorded identification is fail-closed");
    }

    scenario = 8;
    address = requests = direct_reads = 0;
    control((control_link)1, "--software-info", 0);
    assert(requests == 1);
    assert(address == 0);
    assert(direct_reads == 0);
    puts("Test 16 PASS: F101 read only; no profile detection or writes");

    puts("ALL SIXTEEN EXISTING AND SIX NEW S55 TESTS PASSED");
    return 0;
}
