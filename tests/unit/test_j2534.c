/*
 * API-level tests through the mock transport: no cable, no libusb device.
 * These cover the defect list in the project brief — every one of them is a
 * behaviour a caller can depend on.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "test.h"
#include "j2534/j2534.h"
#include "op_device.h"
#include "mock_transport.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

static J_U32 open_device(void)
{
    J_U32 dev = 0;
    mock_reset();
    mock_install_openport_responder();
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "PassThruOpen");
    return dev;
}

static void shut(J_U32 dev) { PassThruClose(dev); op_device_set_factory(NULL); }

static int tx_contains(const char *needle)
{
    size_t n = 0;
    const uint8_t *tx = mock_tx(&n);
    size_t need = strlen(needle);
    size_t i;
    if (need > n) return 0;
    for (i = 0; i + need <= n; i++)
        if (memcmp(tx + i, needle, need) == 0) return 1;
    return 0;
}

static void null_parameters(void)
{
    J_U32 dev, ch = 0, n = 1;
    PASSTHRU_MSG m;

    /* Before any device exists, every entry point must refuse cleanly. */
    op_device_set_factory(mock_open);
    mock_reset();
    CHECK_EQ(PassThruOpen(NULL, NULL), ERR_NULL_PARAMETER, "Open(NULL id)");

    dev = open_device();

    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, NULL),
             ERR_NULL_PARAMETER, "Connect(NULL channel)");
    CHECK_EQ(PassThruReadMsgs(6, &m, NULL, 10),
             ERR_NULL_PARAMETER, "ReadMsgs(NULL count)");
    CHECK_EQ(PassThruWriteMsgs(6, NULL, &n, 10),
             ERR_NULL_PARAMETER, "WriteMsgs(NULL msg)");
    CHECK_EQ(PassThruGetLastError(NULL), ERR_NULL_PARAMETER,
             "GetLastError(NULL)");

    /* The old driver dereferenced mask/pattern before checking them; a caller
     * passing NULL got a crash instead of a return code. */
    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch), STATUS_NOERROR,
             "Connect for filter tests");
    {
        J_U32 fid = 0;
        PASSTHRU_MSG mask, pat, fc;
        memset(&mask, 0, sizeof mask); mask.DataSize = 4;
        memset(&pat,  0, sizeof pat);  pat.DataSize  = 4;
        memset(&fc,   0, sizeof fc);   fc.DataSize   = 4;

        CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, NULL, &pat, &fc, &fid),
                 ERR_NULL_PARAMETER, "StartMsgFilter(NULL mask)");
        CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, NULL, &fc, &fid),
                 ERR_NULL_PARAMETER, "StartMsgFilter(NULL pattern)");
        CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, NULL, &fid),
                 ERR_NULL_PARAMETER, "StartMsgFilter(NULL flow control)");
        CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, &fc, NULL),
                 ERR_NULL_PARAMETER, "StartMsgFilter(NULL id)");
    }
    shut(dev);
}

static void connect_and_channels(void)
{
    J_U32 dev = open_device(), ch = 0, ch2 = 0;

    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch), STATUS_NOERROR,
             "Connect ISO15765");
    CHECK_EQ(ch, ISO15765, "channel id is the protocol id");
    CHECK(tx_contains("ato6 0 500000 0 "), "Connect emits ato6");

    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch2), ERR_CHANNEL_IN_USE,
             "second Connect on the same protocol");

    CHECK_EQ(PassThruConnect(dev, 99, 0, 500000, &ch2), ERR_INVALID_PROTOCOL_ID,
             "Connect with a bad protocol");
    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 0, &ch2), ERR_INVALID_BAUDRATE,
             "Connect with zero baud");

    CHECK_EQ(PassThruDisconnect(ch), STATUS_NOERROR, "Disconnect");
    CHECK(tx_contains("atc6 "), "Disconnect emits atc6");
    CHECK_EQ(PassThruDisconnect(ch), ERR_INVALID_CHANNEL_ID,
             "Disconnect twice");
    CHECK_EQ(PassThruReadMsgs(ch, NULL, NULL, 0), ERR_NULL_PARAMETER,
             "ReadMsgs on a closed channel");
    shut(dev);
}

/* Periodic messages run in the firmware, in the form Tactrix's DLL sends:
 * `atm<ch> <interval_us> 0 <txflags> <len>` + payload, answered `arm<ch> <id>`,
 * stopped with `atn<ch> <id>`. */
static void periodic_is_firmware_scheduled(void)
{
    J_U32 dev = open_device(), ch = 0, id = 99;
    PASSTHRU_MSG m;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765;
    m.TxFlags    = ISO15765_FRAME_PAD;
    m.DataSize   = 6;
    m.Data[3] = 0xE0; m.Data[4] = 0x3E; m.Data[5] = 0x00;

    mock_clear_tx();
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 100), STATUS_NOERROR,
             "StartPeriodicMsg accepted");
    CHECK(tx_contains("atm6 100000 0 64 6 "),
          "the firmware is asked in microseconds, with the message's TxFlags");
    CHECK_EQ(id, 0, "the id is the one the device handed out");

    mock_clear_tx();
    sleep_us(50000);
    CHECK(!tx_contains("att6"), "nothing is transmitted from the host");

    CHECK_EQ(PassThruStopPeriodicMsg(ch, id + 100), ERR_INVALID_MSG_ID,
             "StopPeriodicMsg with a bad id");
    CHECK(!tx_contains("atn6"), "and the bad id never reaches the device");
    CHECK_EQ(PassThruStopPeriodicMsg(ch, id), STATUS_NOERROR, "StopPeriodicMsg");
    CHECK(tx_contains("atn6 0 "), "the firmware is told to stop it");
    CHECK_EQ(PassThruStopPeriodicMsg(ch, id), ERR_INVALID_MSG_ID,
             "a stopped message is forgotten");

    /* Outside J2534's 5-65535 ms, forwarded as the vendor DLL forwards it. */
    mock_clear_tx();
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 1), STATUS_NOERROR,
             "a 1 ms interval goes to the firmware, which runs it");
    CHECK(tx_contains("atm6 1000 0 64 6 "), "as 1000 us");
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 70000), STATUS_NOERROR,
             "and so does 70 s");
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 4294968),
             ERR_INVALID_TIME_INTERVAL, "only an interval the microsecond field cannot hold is refused");
    m.DataSize = 3;
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 100), ERR_INVALID_MSG,
             "a message too short to carry a CAN id is refused, as WriteMsgs refuses it");
    shut(dev);
}

static void programming_voltage(void)
{
    J_U32 dev = open_device();

    mock_clear_tx();
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 12, 17000), STATUS_NOERROR,
             "a voltage is applied");
    CHECK(tx_contains("atv 12 17000 "), "and reaches the wire");

    mock_clear_tx();
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 12, 0xFFFFFFFFUL),
             STATUS_NOERROR, "VOLTAGE_OFF");
    CHECK(tx_contains("atv 12 -1 "), "VOLTAGE_OFF reaches the wire signed, as the vendor sends it");
    shut(dev);
}

/* The firmware grounds K or L under an open ISO9141 channel without complaint,
 * which ends communication on it. */
static void kline_pins_are_not_grounded_under_a_channel(void)
{
    J_U32 dev = open_device(), ch = 0, ch2 = 0;

    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &ch), STATUS_NOERROR, "connect ISO9141");
    mock_clear_tx();
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 7, SHORT_TO_GROUND), ERR_CHANNEL_IN_USE,
             "K is not grounded under an open K-line channel");
    CHECK(!tx_contains("atv"), "refused grounding never reaches the wire");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 15, SHORT_TO_GROUND), STATUS_NOERROR,
             "L is free under a K-line channel: the firmware's use of it is unmeasured");
    PassThruDisconnect(ch);
    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &ch2), STATUS_NOERROR,
             "and a K-line channel opens with L grounded");
    PassThruDisconnect(ch2);
    CHECK_EQ(PassThruConnect(dev, ISO14230_L, 0, 10400, &ch2), ERR_CHANNEL_IN_USE,
             "but an L-line channel does not");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 15, VOLTAGE_OFF), STATUS_NOERROR, "release L");

    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 7, SHORT_TO_GROUND), STATUS_NOERROR,
             "K grounded with no channel open");
    CHECK_EQ(PassThruConnect(dev, ISO14230, ISO9141_K_LINE_ONLY, 10400, &ch), ERR_CHANNEL_IN_USE,
             "a K-line channel is refused while K is grounded");
    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch), STATUS_NOERROR,
             "CAN is unaffected");
    PassThruDisconnect(ch);
    CHECK_EQ(PassThruConnect(dev, ISO9141_L, 0, 10400, &ch), STATUS_NOERROR,
             "and so is an L-line channel, which does not use K");
    shut(dev);
}

/* J2534-1 requires ten periodic messages per channel; the firmware holds ten. */
static void periodic_limit_is_per_channel(void)
{
    J_U32 dev = open_device(), can = 0, iso = 0, id = 0;
    PASSTHRU_MSG m;
    int i;

    PassThruConnect(dev, CAN, 0, 500000, &can);
    PassThruConnect(dev, ISO15765, 0, 500000, &iso);
    memset(&m, 0, sizeof m);
    m.ProtocolID = CAN;
    m.DataSize = 5;
    m.Data[2] = 0x07; m.Data[3] = 0xFF;
    for (i = 0; i < 10; i++)
        CHECK_EQ(PassThruStartPeriodicMsg(can, &m, &id, 1000), STATUS_NOERROR,
                 "ten periodic messages on one channel");
    mock_clear_tx();
    CHECK_EQ(PassThruStartPeriodicMsg(can, &m, &id, 1000), ERR_EXCEEDED_LIMIT,
             "the eleventh is refused");
    CHECK(!tx_contains("atm"), "without asking the device");
    m.ProtocolID = ISO15765;
    m.DataSize = 6;
    CHECK_EQ(PassThruStartPeriodicMsg(iso, &m, &id, 1000), STATUS_NOERROR,
             "another channel has its own ten");
    CHECK_EQ(PassThruStopPeriodicMsg(can, id), ERR_INVALID_MSG_ID,
             "and its id does not stop a message on the first channel");
    mock_clear_tx();
    CHECK_EQ(PassThruIoctl(can, CLEAR_PERIODIC_MSGS, NULL, NULL), STATUS_NOERROR, "clear");
    CHECK(tx_contains("atl5 ") && !tx_contains("atn"), "one atl stops every message on the channel, as the vendor DLL does");
    CHECK_EQ(PassThruIoctl(iso, CLEAR_PERIODIC_MSGS, NULL, NULL), STATUS_NOERROR, "clear");
    CHECK(tx_contains("atl6 "), "on the other channel too");
    m.ProtocolID = CAN;
    m.DataSize = 5;
    CHECK_EQ(PassThruStartPeriodicMsg(can, &m, &id, 1000), STATUS_NOERROR,
             "and the channel has room again");
    shut(dev);
}

/* Tactrix's own canlogger connects with SNIFF_MODE | CAN_ID_BOTH; the flag
 * goes to the firmware as the vendor DLL sends it. */
static void sniff_mode_is_passed_through(void)
{
    J_U32 dev = open_device(), ch = 0;

    mock_clear_tx();
    CHECK_EQ(PassThruConnect(dev, CAN, SNIFF_MODE | CAN_ID_BOTH, 500000, &ch), STATUS_NOERROR,
             "SNIFF_MODE opens the channel");
    CHECK(tx_contains("ato5 268437504 500000 0 "), "and the flags reach the firmware");
    shut(dev);
}

/* Every voltage pin shares one supply, so a second pin would silently move
 * the first pin's voltage: J2534-1 7.2.11 says one pin at a time. */
static void one_pin_carries_voltage(void)
{
    J_U32 dev = open_device();

    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 13, 5000), STATUS_NOERROR, "5 V on pin 13");
    mock_clear_tx();
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 12, 9000), ERR_PIN_INVALID,
             "a second pin is refused with the code Figure 22 names");
    CHECK(!tx_contains("atv"), "and never reaches the wire");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 13, 8000), STATUS_NOERROR,
             "the same pin can be changed");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 12, SHORT_TO_GROUND), STATUS_NOERROR,
             "grounding another pin is not a voltage");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 13, VOLTAGE_OFF), STATUS_NOERROR, "pin 13 off");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 12, 9000), STATUS_NOERROR,
             "then another pin may take the supply");
    shut(dev);

    dev = open_device();
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 13, 5000), STATUS_NOERROR,
             "a reopened session starts with no pin powered");
    shut(dev);
}

/* J2534-2 ids open the firmware channels Tactrix's DLL opens them on, and the
 * J2534-1 ids the firmware has no channel for never reach it. Firmware
 * channels 7-9 are the L line and the jack: sending SCI_A_ENGINE as `ato7`
 * opened ISO9141 on L and reported success. */
static void j2534_2_channels(void)
{
    J_U32 dev = open_device(), ch = 0;
    static const struct { J_U32 proto; J_U32 channel; const char *wire; } map[] = {
        { ISO9141_CH1,  3, "ato3 " }, { ISO14230_CH1, 4, "ato4 " },
        { CAN_CH1,      5, "ato5 " }, { ISO15765_CH1, 6, "ato6 " },
        { ISO9141_L,    7, "ato7 " }, { ISO14230_L,   8, "ato8 " },
        { ISO9141_INNO, 9, "ato9 " },
    };
    static const J_U32 refused[] = { J1850VPW, J1850PWM, SCI_A_ENGINE, SCI_A_TRANS,
                                     SCI_B_ENGINE, SCI_B_TRANS, 0, 0x9080UL };
    size_t i;

    for (i = 0; i < sizeof map / sizeof map[0]; i++) {
        mock_clear_tx();
        CHECK_EQ(PassThruConnect(dev, map[i].proto, 0, 10400, &ch), STATUS_NOERROR,
                 map[i].wire);
        CHECK_EQ(ch, map[i].channel, map[i].wire);
        CHECK(tx_contains(map[i].wire), "sent as %s", map[i].wire);
        CHECK_EQ(PassThruDisconnect(ch), STATUS_NOERROR, "disconnect");
    }

    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &ch), STATUS_NOERROR, "ISO9141");
    CHECK_EQ(PassThruConnect(dev, ISO9141_K, 0, 10400, &ch), ERR_CHANNEL_IN_USE,
             "ISO9141_K is the same channel");
    PassThruDisconnect(3);

    mock_clear_tx();
    for (i = 0; i < sizeof refused / sizeof refused[0]; i++)
        CHECK_EQ(PassThruConnect(dev, refused[i], 0, 7812, &ch), ERR_INVALID_PROTOCOL_ID,
                 "a protocol with no firmware channel is refused");
    CHECK(!tx_contains("ato"), "and none of them reaches the wire");

    CHECK_EQ(PassThruConnect(dev, ISO9141_L, 0, 10400, &ch), STATUS_NOERROR, "ISO9141_L");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 15, SHORT_TO_GROUND), ERR_CHANNEL_IN_USE,
             "L is not grounded under an L-line channel");
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 7, SHORT_TO_GROUND), STATUS_NOERROR,
             "K is free under it");
    shut(dev);
}

/* Defect 5: GetLastError returned an empty string, so a caller could not
 * report why anything failed. */
static void last_error_is_useful(void)
{
    J_U32 dev = open_device();
    char buf[80];

    PassThruDisconnect(9);                     /* guaranteed to fail */
    memset(buf, 0, sizeof buf);
    CHECK_EQ(PassThruGetLastError(buf), STATUS_NOERROR, "GetLastError returns ok");
    CHECK(strlen(buf) > 0, "GetLastError describes the failure");
    CHECK(strstr(buf, "ERR_INVALID_CHANNEL_ID") != NULL,
          "GetLastError names the code, got \"%s\"", buf);
    shut(dev);
}

/* Defect 3: a wedged cable must produce ERR_TIMEOUT, never a hang. */
static void timeouts_are_honoured(void)
{
    J_U32 dev, ch = 0, n = 1;
    PASSTHRU_MSG m;

    dev = open_device();
    PassThruConnect(dev, ISO15765, 0, 500000, &ch);

    /* A silent device: the responder is removed, so nothing ever replies. */
    mock_set_responder(NULL);
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765;
    m.DataSize = 6;
    n = 1;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), ERR_TIMEOUT,
             "write to a silent device times out");
    CHECK_EQ(n, 0, "no messages reported as written");

    mock_install_openport_responder();

    /* Reading with nothing queued returns promptly and says so. */
    {
        PASSTHRU_MSG got[2];
        J_U32 count = 2;
        CHECK_EQ(PassThruReadMsgs(ch, got, &count, 50), ERR_BUFFER_EMPTY,
                 "empty read reports ERR_BUFFER_EMPTY");
        CHECK_EQ(count, 0, "empty read reports zero messages");
    }
    shut(dev);
}

/* Defect 2: transport failures were ignored and success returned regardless. */
static void transport_failures_propagate(void)
{
    J_U32 dev = open_device(), ch = 0, n = 1;
    PASSTHRU_MSG m;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765;
    m.DataSize = 6;

    mock_fail_writes(1, OP_ERR_IO);
    n = 1;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), ERR_FAILED,
             "a failed USB write is reported");

    mock_fail_writes(1, OP_ERR_NO_DEVICE);
    n = 1;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), ERR_DEVICE_NOT_CONNECTED,
             "an unplugged cable is reported");
    shut(dev);
}

/* J2534-1 7.2.1: any function called before a successful PassThruOpen, or
 * after PassThruClose, returns ERR_INVALID_DEVICE_ID. */
static void device_absent(void)
{
    J_U32 dev = 0, n = 1;
    PASSTHRU_MSG m;
    op_device_set_factory(NULL);
    mock_reset();
    memset(&m, 0, sizeof m);
    CHECK_EQ(PassThruClose(1), ERR_INVALID_DEVICE_ID, "Close before open");
    CHECK_EQ(PassThruConnect(1, ISO15765, 0, 500000, &dev),
             ERR_INVALID_DEVICE_ID, "Connect before open");
    CHECK_EQ(PassThruDisconnect(6), ERR_INVALID_DEVICE_ID, "Disconnect before open");
    CHECK_EQ(PassThruReadMsgs(6, &m, &n, 0), ERR_INVALID_DEVICE_ID, "ReadMsgs before open");
    CHECK_EQ(PassThruWriteMsgs(6, &m, &n, 0), ERR_INVALID_DEVICE_ID, "WriteMsgs before open");
    CHECK_EQ(PassThruIoctl(1, READ_VBATT, NULL, &dev),
             ERR_INVALID_DEVICE_ID, "Ioctl before open");
    CHECK_EQ(PassThruSetProgrammingVoltage(1, 12, VOLTAGE_OFF),
             ERR_INVALID_DEVICE_ID, "SetProgrammingVoltage before open");
}

struct blocked_read { J_U32 ch; long rc; J_U32 count; long ms; };

static void *blocked_read_main(void *arg)
{
    struct blocked_read *b = (struct blocked_read *)arg;
    PASSTHRU_MSG m;
    struct timeval t0, t1;
    b->count = 1;
    gettimeofday(&t0, NULL);
    b->rc = PassThruReadMsgs(b->ch, &m, &b->count, 5000);
    gettimeofday(&t1, NULL);
    b->ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_usec - t0.tv_usec) / 1000L;
    return NULL;
}

/* A GUI application reads on one thread and closes from another. The read
 * must return promptly, with the post-close code, instead of sleeping out its
 * timeout on a device that no longer exists. */
static void close_wakes_a_blocked_read(void)
{
    J_U32 dev = open_device();
    struct blocked_read b;
    pthread_t t;

    b.ch = 0;
    PassThruConnect(dev, ISO15765, 0, 500000, &b.ch);
    pthread_create(&t, NULL, blocked_read_main, &b);
    sleep_us(50000);
    CHECK_EQ(PassThruClose(dev), STATUS_NOERROR, "Close while a read is blocked");
    pthread_join(t, NULL);
    CHECK_EQ(b.rc, ERR_INVALID_DEVICE_ID, "the read reports the device closed");
    CHECK_EQ(b.count, 0, "with no messages");
    CHECK(b.ms < 1000, "and returned at once, not after its 5 s timeout (%ld ms)", b.ms);
    op_device_set_factory(NULL);
}

static void filters(void)
{
    J_U32 dev = open_device(), ch = 0, fid = 99;
    PASSTHRU_MSG mask, pat, fc;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);

    memset(&mask, 0, sizeof mask); mask.ProtocolID = ISO15765; mask.DataSize = 4;
    memset(&pat,  0, sizeof pat);  pat.ProtocolID  = ISO15765; pat.DataSize  = 4;
    memset(&fc,   0, sizeof fc);   fc.ProtocolID   = ISO15765; fc.DataSize   = 4;
    mask.Data[0]=0xFF; mask.Data[1]=0xFF; mask.Data[2]=0xFF; mask.Data[3]=0xFF;
    pat.Data[2]=0x07;  pat.Data[3]=0xE8;
    fc.Data[2]=0x07;   fc.Data[3]=0xE0;

    mock_clear_tx();
    {
        unsigned before = mock_writes();
        CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, &fc, &fid),
                 STATUS_NOERROR, "flow-control filter accepted");
        CHECK_EQ(mock_writes() - before, 1, "the filter's line and messages go out as one write");
    }
    CHECK_EQ(fid, 0, "filter id from the device");
    /* The device takes ONE per-message length, then that many messages. */
    CHECK(tx_contains("atf6 3 0 4 "), "filter command encoding");

    /* Mismatched lengths would silently shift the pattern on the wire. */
    pat.DataSize = 5;
    CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, &fc, &fid),
             ERR_INVALID_MSG, "mismatched filter message lengths rejected");
    pat.DataSize = 4;

    mask.DataSize = 0;
    CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, &fc, &fid),
             ERR_INVALID_MSG, "zero-length filter rejected");
    mask.DataSize = 4;

    CHECK_EQ(PassThruStartMsgFilter(ch, 42, &mask, &pat, &fc, &fid),
             ERR_INVALID_MSG, "unknown filter type rejected");

    /* A flow-control message on a PASS/BLOCK filter is ignored, as the
     * vendor DLL ignores it: two messages go out, with the mask's flags. */
    mock_clear_tx();
    fc.TxFlags = ISO15765_FRAME_PAD;
    CHECK_EQ(PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &pat, &fc, &fid),
             STATUS_NOERROR, "flow control on a PASS filter ignored");
    CHECK(tx_contains("atf6 1 0 4 "), "with the mask's flags, not the ignored message's");
    CHECK_EQ(PassThruStartMsgFilter(ch, BLOCK_FILTER, &mask, &pat, &fc, &fid),
             STATUS_NOERROR, "flow control on a BLOCK filter ignored");
    fc.TxFlags = 0;
    CHECK_EQ(PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &pat, NULL, &fid),
             STATUS_NOERROR, "PASS filter without flow control accepted");

    CHECK_EQ(PassThruStopMsgFilter(ch, 0), STATUS_NOERROR, "StopMsgFilter");
    shut(dev);
}

/* Defect 6: IOCTLs 4, 9, 10 and 11-14 were missing entirely. */
static void ioctls(void)
{
    J_U32 dev = open_device(), ch = 0, v = 0;
    SCONFIG cfg[2];
    SCONFIG_LIST list;

    CHECK_EQ(PassThruIoctl(dev, READ_VBATT, NULL, &v), STATUS_NOERROR,
             "READ_VBATT");
    CHECK_EQ(v, 12480, "READ_VBATT millivolts");

    CHECK_EQ(PassThruIoctl(dev, READ_PROG_VOLTAGE, NULL, &v), STATUS_NOERROR,
             "READ_PROG_VOLTAGE");
    CHECK(tx_contains("atr 12 "), "READ_PROG_VOLTAGE without a pin reads pin 12");
    {
        J_U32 pin = PIN_VADJ;
        mock_clear_tx();
        CHECK_EQ(PassThruIoctl(dev, READ_PROG_VOLTAGE, &pin, &v), STATUS_NOERROR,
                 "READ_PROG_VOLTAGE with a pin, as Tactrix's DLL takes it");
        CHECK(tx_contains("atr 17 "), "the named pin reaches the wire");
        CHECK_EQ(v, 5794, "and its reading comes back");
        pin = 2;
        CHECK_EQ(PassThruIoctl(dev, READ_PROG_VOLTAGE, &pin, &v), ERR_PIN_INVALID,
                 "an unreadable pin is the device's ERR_PIN_INVALID");
        {
            char err[80];
            PassThruGetLastError(err);
            CHECK(strstr(err, "ERR_PIN_INVALID") != NULL,
                  "a failed pin read leaves a last-error text, got \"%s\"", err);
        }
    }

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);

    cfg[0].Parameter = ISO15765_BS;    cfg[0].Value = 0;
    cfg[1].Parameter = ISO15765_STMIN; cfg[1].Value = 0;
    list.NumOfParams = 2;
    list.ConfigPtr   = cfg;
    CHECK_EQ(PassThruIoctl(ch, SET_CONFIG, &list, NULL), STATUS_NOERROR,
             "SET_CONFIG");
    CHECK(tx_contains("ats6 30 0 "), "SET_CONFIG encoding");

    cfg[0].Parameter = DATA_RATE;
    list.NumOfParams = 1;
    CHECK_EQ(PassThruIoctl(ch, GET_CONFIG, &list, NULL), STATUS_NOERROR,
             "GET_CONFIG");
    CHECK_EQ(cfg[0].Value, 500000, "GET_CONFIG returns the value");

    CHECK_EQ(PassThruIoctl(ch, SET_CONFIG, NULL, NULL), ERR_NULL_PARAMETER,
             "SET_CONFIG with a NULL list");

    CHECK_EQ(PassThruIoctl(ch, CLEAR_RX_BUFFER, NULL, NULL), STATUS_NOERROR,
             "CLEAR_RX_BUFFER");
    CHECK_EQ(PassThruIoctl(ch, CLEAR_TX_BUFFER, NULL, NULL), STATUS_NOERROR,
             "CLEAR_TX_BUFFER");
    CHECK_EQ(PassThruIoctl(ch, CLEAR_PERIODIC_MSGS, NULL, NULL), STATUS_NOERROR,
             "CLEAR_PERIODIC_MSGS is implemented");
    mock_clear_tx();
    CHECK_EQ(PassThruIoctl(ch, CLEAR_MSG_FILTERS, NULL, NULL), STATUS_NOERROR,
             "CLEAR_MSG_FILTERS is implemented");
    CHECK(tx_contains("atk6 -1 "), "as one atk -1, which reaches filter ids past any host-side table");

    /* J1850 only, and this device rejects J1850 outright. Saying so is better
     * than a silent success the caller cannot detect. */
    CHECK_EQ(PassThruIoctl(ch, CLEAR_FUNCT_MSG_LOOKUP_TABLE, NULL, NULL),
             ERR_NOT_SUPPORTED, "functional message table is refused");

    CHECK_EQ(PassThruIoctl(ch, 0xDEAD, NULL, NULL), ERR_INVALID_IOCTL_ID,
             "unknown ioctl id");
    shut(dev);
}

static void read_version(void)
{
    J_U32 dev = open_device();
    char fw[80], dll[80], api[80];

    CHECK_EQ(PassThruReadVersion(dev, fw, dll, api), STATUS_NOERROR,
             "ReadVersion");
    CHECK_STR(fw, "1.17.4877", "firmware version parsed from ari");
    CHECK(strlen(dll) > 0, "dll version present");
    CHECK_STR(api, "04.04", "api version");
    CHECK_EQ(PassThruReadVersion(dev, NULL, dll, api), ERR_NULL_PARAMETER,
             "ReadVersion(NULL)");
    shut(dev);
}

/*
 * Every read below asks for more messages than the wire will deliver, so the
 * conformant return is ERR_TIMEOUT with the messages that did arrive still
 * counted and delivered — not STATUS_NOERROR. Reporting success for a short
 * read would leave a caller unable to tell a finished exchange from an ECU
 * that went quiet.
 */
/* With LOOPBACK on an ISO15765 channel the firmware reports the echoes on raw
 * CAN channel 5; here the echo of the flow-control frame the cable sent (bench
 * ECU, 2026-09-24). Tactrix's DLL delivers them to the ISO15765 channel as the
 * firmware reported them; an open CAN channel keeps them. */
static void iso15765_loopback_echo(void)
{
    J_U32 dev = open_device(), iso = 0, can = 0, count;
    PASSTHRU_MSG got[4];
    const uint8_t echo[] = { 'a','r','5', 0x11, 0x20, 0,0,0x40,0x00,
                             0x00,0x00,0x07,0xB5, 0x30,0,0,0,0,0,0,0 };

    PassThruConnect(dev, ISO15765, 0, 500000, &iso);
    mock_push(echo, sizeof echo);
    count = 4;
    CHECK_EQ(PassThruReadMsgs(iso, got, &count, 300), ERR_TIMEOUT, "echo read on the ISO15765 channel");
    CHECK_EQ(count, 1, "one echo");
    CHECK_EQ(got[0].ProtocolID, CAN, "ProtocolID CAN, as the vendor DLL delivers it");
    CHECK_EQ(got[0].RxStatus, TX_MSG_TYPE, "marked as transmitted");
    CHECK_EQ(got[0].DataSize, 12, "the whole frame");
    CHECK_EQ(got[0].Data[4], 0x30, "flow-control frame intact");
    CHECK_EQ(got[0].Timestamp, 0x4000, "timestamp preserved");

    PassThruConnect(dev, CAN, 0, 500000, &can);
    mock_push(echo, sizeof echo);
    count = 4;
    CHECK_EQ(PassThruReadMsgs(can, got, &count, 300), ERR_TIMEOUT, "with a CAN channel open");
    CHECK_EQ(count, 1, "the echo is delivered there");
    count = 4;
    CHECK_EQ(PassThruReadMsgs(iso, got, &count, 0), ERR_BUFFER_EMPTY, "and not on the ISO15765 channel");
    shut(dev);
}

static void receive_path(void)
{
    J_U32 dev = open_device(), ch = 0, count;
    PASSTHRU_MSG got[4];

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);

    /* Framing here follows what the vehicle actually sent (PROTOCOL.md §7,
     * measured 2026-06-17). tests/unit/test_golden.c replays the recorded
     * exchange byte for byte; this test covers each frame shape in isolation. */

    /* A single-frame message is one END frame. No START precedes it. */
    {
        const uint8_t f[] = { 'a','r','6', 0x0B, 0x40, 0,0,0x10,0x00,
                              0x00,0x00,0x07,0xE8, 0x7E, 0x00 };
        mock_push(f, sizeof f);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 500), ERR_TIMEOUT,
             "single-frame message received");
    CHECK_EQ(count, 1, "one message");
    CHECK_EQ(got[0].DataSize, 6, "payload is CAN id plus data");
    CHECK_EQ(got[0].Data[3], 0xE8, "CAN id preserved");
    CHECK_EQ(got[0].Data[4], 0x7E, "payload preserved");
    CHECK_EQ(got[0].Timestamp, 0x1000, "timestamp preserved");
    CHECK_EQ(got[0].RxStatus, 0, "a complete message carries no indication bits");

    /* A segmented message: a START frame with the CAN id only announces it,
     * then END-terminated frames carry the id again plus the data, every
     * chunk repeating the id. The announcement is its own J2534 indication;
     * the data is one message with the id once. */
    {
        const uint8_t a[] = { 'a','r','6', 0x09, 0x80, 0,0,0x20,0x00, 0x00,0x00,0x07,0xE8 };
        const uint8_t b[] = { 'a','r','6', 0x0B, 0x00, 0,0,0x20,0x01, 0x00,0x00,0x07,0xE8, 0xAA,0xBB };
        const uint8_t c[] = { 'a','r','6', 0x0B, 0x40, 0,0,0x20,0x02, 0x00,0x00,0x07,0xE8, 0xCC,0xDD };
        mock_push(a, sizeof a);
        mock_push(b, sizeof b);
        mock_push(c, sizeof c);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 500), ERR_TIMEOUT,
             "segmented message received");
    CHECK_EQ(count, 2, "an indication, then one reassembled message");
    CHECK_EQ(got[0].RxStatus, ISO15765_FIRST_FRAME, "first-frame indication flagged");
    CHECK_EQ(got[0].DataSize, 4, "indication carries the CAN id only");
    CHECK_EQ(got[1].RxStatus, 0, "data message carries no indication bits");
    CHECK_EQ(got[1].DataSize, 8, "reassembled length: id once, then data");
    CHECK_EQ(got[1].Data[3], 0xE8, "CAN id once at the front");
    CHECK_EQ(got[1].Data[4], 0xAA, "second frame appended");
    CHECK_EQ(got[1].Data[7], 0xDD, "third frame appended");
    CHECK_EQ(got[1].ExtraDataIndex, 8, "ExtraDataIndex = DataSize");

    /* A single START|END frame is still a complete message (unobserved on
     * receive; kept because it is what the bit definitions imply). */
    {
        const uint8_t f[] = { 'a','r','6', 0x0B, 0xC0, 0,0,0x30,0x00,
                              0x00,0x00,0x07,0xE8, 0x7E, 0x00 };
        mock_push(f, sizeof f);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 500), ERR_TIMEOUT,
             "START|END frame received");
    CHECK_EQ(count, 1, "one message");
    CHECK_EQ(got[0].RxStatus, 0, "no indication bits on a complete message");
    CHECK_EQ(got[0].DataSize, 6, "payload intact");

    /* A transmit indication (0x10, id only) is delivered as TX_DONE and must
     * not be glued onto the message that follows it. */
    {
        const uint8_t ind[] = { 'a','r','6', 0x09, 0x10, 0,0,0x40,0x00, 0x00,0x00,0x07,0xE0 };
        const uint8_t rsp[] = { 'a','r','6', 0x0B, 0x40, 0,0,0x40,0x01,
                                0x00,0x00,0x07,0xE8, 0x7E, 0x00 };
        mock_push(ind, sizeof ind);
        mock_push(rsp, sizeof rsp);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 500), ERR_TIMEOUT,
             "transmit indication then reply");
    CHECK_EQ(count, 2, "two messages");
    CHECK_EQ(got[0].RxStatus, TX_MSG_TYPE | TX_DONE, "TX_DONE indication");
    /* J2534-1 section 8.6: DataSize 4, Data the CAN id of the message just
     * sent, ExtraDataIndex zero. The vendor DLL reports it the same way. */
    CHECK_EQ(got[0].DataSize, 4, "a TxDone indication carries the CAN id");
    CHECK_EQ(got[0].Data[3], 0xE0, "of the message just sent");
    CHECK_EQ(got[0].ExtraDataIndex, 0, "and reports ExtraDataIndex zero");
    CHECK_EQ(got[1].RxStatus, 0, "the reply is a plain received message");
    CHECK_EQ(got[1].DataSize, 6, "the reply is not contaminated by the indication");
    CHECK_EQ(got[1].Data[3], 0xE8, "reply CAN id at the front, once");

    /* A transmit echo: START|LOOPBACK with the id announces it, then
     * END|LOOPBACK carries the echoed data. Both flagged as our own transmit. */
    {
        const uint8_t a[] = { 'a','r','6', 0x09, 0xA0, 0,0,0x50,0x00, 0x00,0x00,0x07,0xE0 };
        const uint8_t b[] = { 'a','r','6', 0x0B, 0x60, 0,0,0x50,0x01,
                              0x00,0x00,0x07,0xE0, 0x3E, 0x00 };
        mock_push(a, sizeof a);
        mock_push(b, sizeof b);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 500), ERR_TIMEOUT,
             "loopback received");
    CHECK_EQ(count, 2, "echo indication then echo data");
    CHECK_EQ(got[0].RxStatus, TX_MSG_TYPE | TX_DONE, "echo start is TX_DONE");
    CHECK(got[1].RxStatus & TX_MSG_TYPE, "echo data sets TX_MSG_TYPE");
    CHECK(!(got[1].RxStatus & START_OF_MESSAGE), "echo data is not a first-frame marker");
    CHECK_EQ(got[1].DataSize, 6, "echo data intact");

    /* A START announcement while a reassembly is still open means the stream
     * lost an END frame. The stale partial must be dropped, not merged. */
    {
        const uint8_t dangling[] = { 'a','r','6', 0x0B, 0x00, 0,0,0x60,0x00,
                                     0x00,0x00,0x07,0xE8, 0x11, 0x22 };
        const uint8_t a[] = { 'a','r','6', 0x09, 0x80, 0,0,0x60,0x01, 0x00,0x00,0x07,0xE8 };
        const uint8_t b[] = { 'a','r','6', 0x0B, 0x40, 0,0,0x60,0x02,
                              0x00,0x00,0x07,0xE8, 0x7E, 0x00 };
        mock_push(dangling, sizeof dangling);
        mock_push(a, sizeof a);
        mock_push(b, sizeof b);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 500), ERR_TIMEOUT,
             "recovery after a lost END frame");
    CHECK_EQ(count, 2, "indication and the new message only");
    CHECK_EQ(got[1].DataSize, 6, "the unterminated bytes were not glued on");
    CHECK_EQ(got[1].Data[4], 0x7E, "new message data intact");
    shut(dev);
}

static void filter_takes_flow_control_flags(void)
{
    /*
     * The device takes one TxFlags for a whole filter. For a flow-control
     * filter the flow-control message is the one it transmits, so an
     * application that sets ISO15765_FRAME_PAD only there — where the standard
     * puts it — must still get padded flow-control frames on the wire. Taking
     * the flags from the mask instead silently produced unpadded ones, which
     * a conforming ECU ignores (ISO 15765-4 clause 8.1), stalling every
     * segmented receive.
     */
    J_U32 dev = open_device(), ch = 0, fid = 0;
    PASSTHRU_MSG mask, pat, fc;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(&mask, 0, sizeof mask); mask.ProtocolID = ISO15765; mask.DataSize = 4; mask.TxFlags = 0;
    memset(&pat,  0, sizeof pat);  pat.ProtocolID  = ISO15765; pat.DataSize  = 4; pat.TxFlags  = 0;
    memset(&fc,   0, sizeof fc);   fc.ProtocolID   = ISO15765; fc.DataSize   = 4;
    fc.TxFlags = ISO15765_FRAME_PAD;

    mock_clear_tx();
    CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, &fc, &fid),
             STATUS_NOERROR, "flow-control filter installed");
    CHECK(tx_contains("atf6 3 64 4"),
          "the flow-control message's pad flag reaches the device");
    CHECK(!tx_contains("atf6 3 0 4"),
          "the mask's empty flags are not what got sent");

    /* A PASS filter transmits nothing, so the mask's flags stand. */
    mock_clear_tx();
    mask.TxFlags = 0;
    CHECK_EQ(PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &pat, NULL, &fid),
             STATUS_NOERROR, "pass filter installed");
    CHECK(tx_contains("atf6 1 0 4"), "a pass filter still uses the mask's flags");
    shut(dev);
}

/* Answers `are 1` for configuration parameter 127, as the firmware answers any
 * parameter a protocol lacks; every other `atg` reads 7. */
static void unsupported_param_responder(const char *line, size_t len,
                                        const uint8_t *payload, size_t payload_len)
{
    char buf[64], r[48];
    unsigned ch = 0, p = 0;
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) { mock_push_str("ari main code version : 1.17.4877\r\n"); return; }
    if ((strncmp(buf, "atg", 3) == 0 || strncmp(buf, "ats", 3) == 0) &&
        sscanf(buf + 3, "%u %u", &ch, &p) == 2) {
        if (p == 127) { mock_push_reply("are 1"); return; }
        if (buf[2] == 'g') { snprintf(r, sizeof r, "arg%u %u 7", ch, p); mock_push_reply(r); return; }
    }
    mock_push_reply("aro");
}

/* Tactrix's DLL goes through a whole GET/SET_CONFIG list and returns the
 * status of its last parameter (tools/ab-official, 2026-09-24). */
static void config_lists_go_through(void)
{
    J_U32 dev = 0, ch = 0;
    SCONFIG cfg[3];
    SCONFIG_LIST list;

    mock_reset();
    mock_set_responder(unsupported_param_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "Open");
    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch), STATUS_NOERROR, "Connect");
    list.NumOfParams = 3; list.ConfigPtr = cfg;

    cfg[0].Parameter = LOOPBACK;    cfg[0].Value = 0;
    cfg[1].Parameter = 127;         cfg[1].Value = 0;
    cfg[2].Parameter = ISO15765_BS; cfg[2].Value = 8;
    mock_clear_tx();
    CHECK_EQ(PassThruIoctl(ch, SET_CONFIG, &list, NULL), STATUS_NOERROR,
             "an unsupported parameter mid-list does not fail the list");
    CHECK(tx_contains("ats6 127 0 ") && tx_contains("ats6 30 8 "),
          "it is sent, and so are the parameters after it");

    cfg[1].Parameter = ISO15765_BS; cfg[2].Parameter = 127;
    CHECK_EQ(PassThruIoctl(ch, SET_CONFIG, &list, NULL), ERR_NOT_SUPPORTED,
             "the last parameter's status is the list's");

    cfg[0].Parameter = 127;       cfg[0].Value = 0xDEAD;
    cfg[1].Parameter = DATA_RATE; cfg[1].Value = 0xDEAD;
    list.NumOfParams = 2;
    CHECK_EQ(PassThruIoctl(ch, GET_CONFIG, &list, NULL), STATUS_NOERROR, "GET_CONFIG likewise");
    CHECK_EQ(cfg[0].Value, 0xDEAD, "the unsupported parameter's value is left alone");
    CHECK_EQ(cfg[1].Value, 7, "the one after it is read");
    shut(dev);
}

/* Acks every command with `aro` and never sends an `ary` init result: the
 * device accepted the command, the ECU said nothing. */
static void bare_ok_responder(const char *line, size_t len,
                              const uint8_t *payload, size_t payload_len)
{
    char buf[64];
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) mock_push_str("ari main code version : 1.17.4877\r\n");
    else mock_push_reply("aro");
}

static void kline_init_ioctls(void)
{
    J_U32 dev = open_device(), ch = 0;
    unsigned char addr = 0x33, keys[8];
    SBYTE_ARRAY in, out;
    PASSTHRU_MSG req, rsp;

    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &ch), STATUS_NOERROR,
             "Connect ISO9141");

    /* Five-baud: the address goes out in decimal on the command line, with
     * no payload; the two keybytes come back as `arw3 85 8 <seq>` and land
     * in the caller's SBYTE_ARRAY with the number stripped. */
    mock_clear_tx();
    in.NumOfBytes = 1; in.BytePtr = &addr;
    out.NumOfBytes = sizeof keys; out.BytePtr = keys;
    CHECK_EQ(PassThruIoctl(ch, FIVE_BAUD_INIT, &in, &out), STATUS_NOERROR, "FIVE_BAUD_INIT");
    CHECK(tx_contains("atw3 51 "), "five-baud command carries the address 0x33 as 51");
    CHECK_EQ(out.NumOfBytes, 2, "two keybytes returned");
    CHECK(keys[0] == 0x55 && keys[1] == 0x08, "keybytes are the device's reply bytes");

    /* Fast init: the request goes out as-is after "aty3 <len> 0"; the ECU's
     * StartCommunication response comes back as a message. */
    mock_clear_tx();
    memset(&req, 0, sizeof req);
    req.ProtocolID = ISO9141; req.DataSize = 4;
    req.Data[0] = 0xC1; req.Data[1] = 0x33; req.Data[2] = 0xF1; req.Data[3] = 0x81;
    CHECK_EQ(PassThruIoctl(ch, FAST_INIT, &req, &rsp), STATUS_NOERROR, "FAST_INIT");
    CHECK(tx_contains("aty3 4 0 "), "fast init command and request on the wire");
    CHECK_EQ(rsp.DataSize, 3, "response length");
    CHECK(rsp.Data[0] == 0xC1 && rsp.Data[2] == 0x8F, "response bytes");
    CHECK_EQ(rsp.ProtocolID, ISO9141, "response carries the channel's protocol");

    CHECK_EQ(PassThruIoctl(ch, FIVE_BAUD_INIT, NULL, &out), ERR_NULL_PARAMETER,
             "FIVE_BAUD_INIT(NULL input)");

    /* A fast init with nothing to send is the wake-up pattern alone, which the
     * standard permits and the firmware supports. */
    req.DataSize = 0;
    CHECK_EQ(PassThruIoctl(ch, FAST_INIT, &req, &rsp), STATUS_NOERROR,
             "FAST_INIT with an empty request is accepted");
    CHECK_EQ(PassThruIoctl(ch, FAST_INIT, NULL, &rsp), STATUS_NOERROR,
             "FAST_INIT with a NULL input is accepted");
    shut(dev);
}

/* A device that acknowledges the init command but reports no answer from the
 * ECU has not initialised anything. Saying otherwise would be the one lie this
 * driver is built to avoid. */
static void kline_init_failure(void)
{
    J_U32 dev, ch = 0;
    PASSTHRU_MSG req, rsp;
    SBYTE_ARRAY in, out;
    unsigned char addr = 0x33, keys[8];

    mock_reset();
    mock_set_responder(bare_ok_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "PassThruOpen");
    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &ch), STATUS_NOERROR, "Connect");

    memset(&rsp, 0xEE, sizeof rsp);
    memset(&req, 0, sizeof req);
    req.ProtocolID = ISO9141; req.DataSize = 4;
    req.Data[0] = 0xC1; req.Data[1] = 0x33; req.Data[2] = 0xF1; req.Data[3] = 0x81;
    CHECK_EQ(PassThruIoctl(ch, FAST_INIT, &req, &rsp), ERR_INIT_FAILED,
             "a fast init the ECU never answered reports ERR_INIT_FAILED");
    CHECK_EQ(rsp.Data[0], 0xEE, "the caller's output is untouched on failure");

    in.NumOfBytes = 1; in.BytePtr = &addr;
    out.NumOfBytes = sizeof keys; out.BytePtr = keys;
    CHECK_EQ(PassThruIoctl(ch, FIVE_BAUD_INIT, &in, &out), ERR_INIT_FAILED,
             "an unanswered five-baud init reports ERR_INIT_FAILED");
    CHECK_EQ(out.NumOfBytes, sizeof keys, "the caller's array is untouched on failure");
    shut(dev);
}

/*
 * A command that times out must not hand its late reply to the next command.
 *
 * Found by the differential harness against real hardware: a transmit the
 * device took 1.2 s to reject was picked up by the following StopMsgFilter,
 * which then reported the transmit's failure as its own. Every result after
 * that point belongs to the previous request — silently.
 */
static void late_reply_is_not_reused(void)
{
    J_U32 dev = open_device(), ch = 0, n = 1;
    PASSTHRU_MSG m;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765;
    m.DataSize = 6;

    /* A silent device: this write must time out. */
    mock_set_responder(NULL);
    n = 1;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), ERR_TIMEOUT,
             "write times out against a silent device");

    /* The device answers late, after the caller has already given up. */
    mock_push_reply("are 9");
    sleep_us(120000);

    /* The next command must get its own reply, not the abandoned one. */
    mock_install_openport_responder();
    CHECK_EQ(PassThruStopMsgFilter(ch, 0), STATUS_NOERROR,
             "next command is unaffected by the abandoned reply");

    /* And the one after that, to prove the pipe stayed in step. */
    {
        J_U32 v = 0;
        CHECK_EQ(PassThruIoctl(dev, READ_VBATT, NULL, &v), STATUS_NOERROR,
                 "pipe still in step");
        CHECK_EQ(v, 12480, "value belongs to this command, not an earlier one");
    }
    shut(dev);
}

/*
 * Timeout bounds the CALL, not each message.
 *
 * Handing every message the full value would let a five-message write take
 * five times as long as the caller allowed. On this device a transmit that
 * gets no bus acknowledgement takes over a second to fail, so the overrun is
 * real: a caller budgeting 200 ms could block for six seconds mid-reflash.
 */
static void write_timeout_is_a_call_budget(void)
{
    J_U32 dev = open_device(), ch = 0, n;
    PASSTHRU_MSG msgs[5];
    struct timeval t0, t1;
    long elapsed;
    int i;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(msgs, 0, sizeof msgs);
    for (i = 0; i < 5; i++) { msgs[i].ProtocolID = ISO15765; msgs[i].DataSize = 6; }

    /* Writes SUCCEED, but take 120 ms each. A silent device would not exercise
     * this: WriteMsgs returns on the first failure and never reaches message
     * two, so only slow-but-working writes distinguish a per-call budget from
     * a per-message one. */
    mock_delay_transmits(120);
    n = 5;
    gettimeofday(&t0, NULL);
    {
        long rc = PassThruWriteMsgs(ch, msgs, &n, 300);
        gettimeofday(&t1, NULL);
        elapsed = (long)((t1.tv_sec - t0.tv_sec) * 1000L +
                         (t1.tv_usec - t0.tv_usec) / 1000L);
        CHECK(rc == ERR_TIMEOUT,
              "5 x 120 ms of writes against a 300 ms budget reports ERR_TIMEOUT "
              "(got %ld)", rc);
    }
    CHECK(elapsed < 500,
          "the call honoured its 300 ms budget (took %ld ms; per-message would "
          "be ~600)", elapsed);
    CHECK(n > 0 && n < 5,
          "and reported the partial count (%lu of 5)", (unsigned long)n);

    mock_delay_transmits(0);
    shut(dev);
}

/*
 * A queue overrun must be reported, not swallowed.
 *
 * Dropping messages and returning success is a silent loss of vehicle data:
 * the caller's view of the bus has a hole in it and no way to know.
 */
static void queue_overrun_is_reported(void)
{
    J_U32 dev = open_device(), ch = 0, count;
    PASSTHRU_MSG got[8];
    char err[80];
    int i;
    int saw_overflow = 0;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);

    /* More messages than the queue holds, delivered while nobody is reading.
     * Each one is queued as a 24-byte header and its 6 data bytes. */
    for (i = 0; i < (int)(OP_RXQ_BYTES / 30u) + 16; i++) {
        uint8_t f[] = { 'a','r','6', 0x0B, 0xC0, 0,0,0x10,(uint8_t)i,
                        0x00,0x00,0x07,0xE8, 0x7E, 0x00 };
        mock_push(f, sizeof f);
        if (i % 2000 == 1999) sleep_us(20000);   /* the mock's own buffer is 64 KB */
    }
    sleep_us(300000);                        /* let the reader drain the pipe */

    for (i = 0; i < 4 && !saw_overflow; i++) {
        count = 8;
        if (PassThruReadMsgs(ch, got, &count, 100) == ERR_BUFFER_OVERFLOW)
            saw_overflow = 1;
    }
    CHECK(saw_overflow, "ReadMsgs reports ERR_BUFFER_OVERFLOW after an overrun");
    if (saw_overflow) {
        memset(err, 0, sizeof err);
        PassThruGetLastError(err);
        CHECK(strstr(err, "dropped") != NULL,
              "and says how many were lost: \"%s\"", err);
    }
    shut(dev);
}

/* A logger that reads rarely must get every frame. Tactrix's DLL delivered
 * 1,460 CAN frames left unread for 29 s; a 64-message queue lost 1,438. Three
 * rounds of 12,000 frames also carry the ring past its wraparound. */
static void large_backlog_is_kept_in_order(void)
{
    J_U32 dev = open_device(), ch = 0, count;
    static PASSTHRU_MSG got[256];
    int round, i, total, in_order;
    long rc;

    PassThruConnect(dev, CAN, 0, 500000, &ch);
    for (round = 0; round < 3; round++) {
        for (i = 0; i < 12000; i++) {
            uint8_t f[] = { 'a','r','5', 0x0B, 0x00, 0,0,0,0,
                            0x00,0x00,0x03,0x59, (uint8_t)(i >> 8), (uint8_t)i };
            mock_push(f, sizeof f);
            if (i % 3000 == 2999) sleep_us(30000);   /* the mock's own buffer is 64 KB */
        }
        sleep_us(300000);
        total = 0; in_order = 1;
        do {
            count = 256;
            rc = PassThruReadMsgs(ch, got, &count, 0);
            for (i = 0; i < (int)count; i++) {
                int v = got[i].Data[4] << 8 | got[i].Data[5];
                if (got[i].DataSize != 6 || v != ((total + i) & 0xFFFF)) in_order = 0;
            }
            total += (int)count;
        } while (count > 0 && rc != ERR_BUFFER_OVERFLOW);
        CHECK_EQ(total, 12000, "every frame of an unread backlog is delivered");
        CHECK(in_order, "in order and intact, round %d", round);
    }
    shut(dev);
}

/* ---- sequence numbers --------------------------------------------------- */

/* Answers every numbered command twice: first with a stale reply carrying the
 * previous number (as a backlog from an earlier session would), then with the
 * real one. A transmit is answered with a failure, so a driver that took the
 * wrong reply would report it on the next call instead. */
static void stale_then_real_responder(const char *line, size_t len,
                                      const uint8_t *payload, size_t payload_len)
{
    char buf[64], stale[64];
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    const char *sp; unsigned long seq = 0;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) { mock_push_str("ari main code version : 1.17.4877\r\n"); return; }
    sp = strrchr(buf, ' ');
    if (sp != NULL) seq = strtoul(sp + 1, NULL, 10);
    if (strncmp(buf, "atr", 3) == 0) {
        snprintf(stale, sizeof stale, "arr 16 999 %lu\r\n", seq - 1);
        mock_push_str(stale);
        mock_push_str("arr 16 12480\r\n");             /* unnumbered: also stale */
        mock_push_reply("arr 16 12480");
    } else if (strncmp(buf, "att", 3) == 0) {
        mock_push_reply("are 9");
    } else {
        snprintf(stale, sizeof stale, "aro %lu\r\n", seq - 1);
        mock_push_str(stale);
        mock_push_reply("aro");
    }
}

/* The number is the LAST trailing token whatever precedes it. A reply with
 * four of them used to run the parser's three-slot tail over its end. */
static void long_tail_responder(const char *line, size_t len,
                                const uint8_t *payload, size_t payload_len)
{
    char buf[64];
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) mock_push_str("ari main code version : 1.17.4877\r\n");
    else if (strncmp(buf, "atr", 3) == 0) mock_push_reply("arr 16 12480 1 2 3");
    else mock_push_reply("aro");
}

static void long_reply_tail_keeps_the_number(void)
{
    J_U32 dev = 0, v = 0;
    mock_reset();
    mock_set_responder(long_tail_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "Open");
    CHECK_EQ(PassThruIoctl(dev, READ_VBATT, NULL, &v), STATUS_NOERROR,
             "a reply with four trailing tokens is matched by its last one");
    CHECK_EQ(v, 12480, "and its value is delivered");
    shut(dev);
}

/* A cable whose firmware NAKs every OUT packet is not a corrupt stream: the
 * open must say the device takes no data. */
static void stalled_cable_is_named(void)
{
    J_U32 dev = 0;
    char err[80];
    mock_reset();
    mock_install_openport_responder();
    op_device_set_factory(mock_open);
    mock_fail_writes(10, OP_ERR_STALLED);
    CHECK_EQ(PassThruOpen(NULL, &dev), ERR_DEVICE_NOT_CONNECTED, "Open on a stalled cable");
    CHECK_EQ(PassThruGetLastError(err), STATUS_NOERROR, "GetLastError");
    CHECK(strstr(err, "takes no USB data") != NULL, "the error names the stall, not a corrupt stream");
}

static void sequence_numbers_are_matched(void)
{
    J_U32 dev = 0, ch = 0, v = 0, n = 1;
    PASSTHRU_MSG m;

    mock_reset();
    mock_set_responder(stale_then_real_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "Open despite a stale reply before every real one");
    CHECK_EQ(PassThruIoctl(dev, READ_VBATT, NULL, &v), STATUS_NOERROR, "READ_VBATT");
    CHECK_EQ(v, 12480, "the numbered reply is taken, not the stale or the unnumbered one");
    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch), STATUS_NOERROR, "Connect");

    /* Fire-and-forget: the transmit goes out unnumbered and gets no reply,
     * and the disconnect that follows gets its own. */
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765; m.DataSize = 6; m.Data[2] = 0x07; m.Data[3] = 0xE0; m.Data[4] = 0x3E;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 0), STATUS_NOERROR, "WriteMsgs with Timeout 0 returns at once");
    CHECK_EQ(n, 1, "and reports the message as queued");
    CHECK(tx_contains("att6 6 0 1000000\r\n"), "the transmit went out unnumbered, with the 1 s budget a zero timeout maps to");
    mock_clear_tx();
    n = 1;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 0xFFFFFFFFUL), ERR_TIMEOUT,
             "a huge Timeout still reports the device's rejection");
    CHECK(tx_contains("att6 6 0 4294967295 "),
          "and the microsecond budget saturates instead of wrapping");
    CHECK_EQ(PassThruDisconnect(ch), STATUS_NOERROR,
             "Disconnect gets its own reply, not the transmit's late failure");
    CHECK_EQ(PassThruClose(dev), STATUS_NOERROR, "Close");
    CHECK_EQ(PassThruClose(dev), ERR_INVALID_DEVICE_ID, "Close again: invalid device id");
    op_device_set_factory(NULL);
}

/* ---- call recording ------------------------------------------------------ */
static void calls_are_recorded(void)
{
    char path[300];
    int fd;
    J_U32 dev, ch = 0, n = 1; PASSTHRU_MSG m; FILE *f; char line[512]; int lines = 0;
    int saw_open = 0, saw_result = 0, saw_write = 0, saw_ioctl = 0;
    snprintf(path, sizeof path, "%s/op_rec_XXXXXX", test_tmpdir());
    fd = mkstemp(path);
    if (fd < 0) { CHECK(0, "mkstemp"); return; }
    close(fd);
    test_setenv("OPENPORT_RECORD", path);
    dev = open_device();
    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    {
        SCONFIG c[2] = { { ISO15765_BS, 0 }, { ISO15765_STMIN, 5 } };
        SCONFIG_LIST l = { 2, c };
        PassThruIoctl(ch, SET_CONFIG, &l, NULL);
    }
    {
        /* Read while the library still holds the file: a line is on disk as
         * soon as its call has been made, for a crash to leave behind. */
        int on_disk = 0;
        f = fopen(path, "r");
        while (f && fgets(line, sizeof line, f))
            if (!strcmp(line, "ioctl 6 2 30=0 31=5\n")) on_disk = 1;
        if (f) fclose(f);
        CHECK(on_disk, "an ioctl is on disk before the next call");
    }
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765; m.TxFlags = ISO15765_FRAME_PAD; m.DataSize = 6;
    m.Data[2] = 0x07; m.Data[3] = 0xE0; m.Data[4] = 0x3E; m.Data[5] = 0x01;
    PassThruWriteMsgs(ch, &m, &n, 1000);
    shut(dev);
    test_setenv("OPENPORT_RECORD", NULL);
    f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        lines++;
        if (!strcmp(line, "open\n")) saw_open = 1;
        if (!strcmp(line, "= 6\n")) saw_result = 1;
        if (!strcmp(line, "write 6 1 1000 6 64 000007e03e01\n")) saw_write = 1;
        if (!strcmp(line, "ioctl 6 2 30=0 31=5\n")) saw_ioctl = 1;
    }
    if (f) fclose(f);
    unlink(path);
    CHECK(lines >= 6, "recorder wrote one line per call");
    CHECK(saw_open, "open is recorded");
    CHECK(saw_result, "the channel id handed out is recorded as '= 6'");
    CHECK(saw_ioctl, "SET_CONFIG parameters are recorded");
    CHECK(saw_write, "a write is recorded with protocol, flags and payload");
}

/* CLEAR_TX_BUFFER has nothing to clear: a transmit is on the wire before
 * WriteMsgs returns. It must not empty the receive queue. */
static void clear_tx_buffer_keeps_received(void)
{
    J_U32 dev = open_device(), ch = 0, count;
    PASSTHRU_MSG got[2];
    const uint8_t f[] = { 'a','r','6', 0x0B, 0x40, 0,0,0x30,0x00,
                          0x00,0x00,0x07,0xE8, 0x7E, 0x00 };

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    mock_push(f, sizeof f);
    sleep_us(50000);
    CHECK_EQ(PassThruIoctl(ch, CLEAR_TX_BUFFER, NULL, NULL), STATUS_NOERROR, "CLEAR_TX_BUFFER");
    count = 2;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 0), STATUS_NOERROR,
             "CLEAR_TX_BUFFER leaves received messages alone");
    CHECK_EQ(count, 1, "the message is still there");

    mock_push(f, sizeof f);
    sleep_us(50000);
    CHECK_EQ(PassThruIoctl(ch, CLEAR_RX_BUFFER, NULL, NULL), STATUS_NOERROR, "CLEAR_RX_BUFFER");
    count = 2;
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 0), ERR_BUFFER_EMPTY, "CLEAR_RX_BUFFER drops them");
    shut(dev);
}

static long ms_between(const struct timeval *a, const struct timeval *b)
{
    return (b->tv_sec - a->tv_sec) * 1000L + (b->tv_usec - a->tv_usec) / 1000L;
}

/* A cable that disappears mid-session must fail every later call at once
 * with ERR_DEVICE_NOT_CONNECTED, not run each one to its timeout. */
static void device_loss_is_reported(void)
{
    J_U32 dev = open_device(), ch = 0, count = 1, v = 0;
    PASSTHRU_MSG m;
    struct timeval t0, t1;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    mock_fail_reads(1, OP_ERR_NO_DEVICE);
    sleep_us(50000);                            /* the reader polls every 10 ms */
    gettimeofday(&t0, NULL);
    CHECK_EQ(PassThruReadMsgs(ch, &m, &count, 5000), ERR_DEVICE_NOT_CONNECTED,
             "a read on an unplugged cable says so");
    gettimeofday(&t1, NULL);
    CHECK(ms_between(&t0, &t1) < 1000, "and says so at once, not after 5 s (%ld ms)",
          ms_between(&t0, &t1));
    CHECK_EQ(PassThruIoctl(dev, READ_VBATT, NULL, &v), ERR_DEVICE_NOT_CONNECTED,
             "a command on an unplugged cable says so");
    {
        char fw[80], dll[80], api[80];
        CHECK_EQ(PassThruReadVersion(dev, fw, dll, api), ERR_DEVICE_NOT_CONNECTED,
                 "so does ReadVersion, cached or not");
    }
    {
        /* Replugged and opened again without a Close in between. */
        J_U32 dev2 = 0;
        mock_reset();
        mock_install_openport_responder();
        CHECK_EQ(PassThruOpen(NULL, &dev2), STATUS_NOERROR, "Open after a lost cable reopens");
        CHECK_EQ(PassThruIoctl(dev2, READ_VBATT, NULL, &v), STATUS_NOERROR, "and the new session works");
        CHECK_EQ(PassThruClose(dev2), STATUS_NOERROR, "Close");
    }
    op_device_set_factory(NULL);

    /* A transport that fails every read without saying the device is gone
     * (a dead pty, a stalled pipe) must not spin the reader, and after a
     * moment counts as a lost cable too. */
    dev = open_device();
    mock_fail_reads(1000000, OP_ERR_IO);
    /* The reader needs 50 consecutive failures. A fixed sleep races
     * scheduler timer coalescing on macOS VMs. ReadVersion has no transport
     * I/O and reports the same device-loss state. Bound the wait so a
     * broken reader still fails the original Ioctl assertion below. */
    {
        char fw[80], dll[80], api[80];
        gettimeofday(&t0, NULL);
        while (PassThruReadVersion(dev, fw, dll, api) == STATUS_NOERROR) {
            gettimeofday(&t1, NULL);
            if (ms_between(&t0, &t1) >= 3000) break;
            sleep_us(20000);
        }
    }
    CHECK_EQ(PassThruIoctl(dev, READ_VBATT, NULL, &v), ERR_DEVICE_NOT_CONNECTED,
             "persistent read errors mean the cable is gone");
    PassThruClose(dev);
    op_device_set_factory(NULL);
}

/* J2534-1 section 7.2.6: a message whose ProtocolID is not the channel's is
 * ERR_MSG_PROTOCOL_ID. The cable would frame it for the channel's protocol
 * and the application could not tell. */
static void message_protocol_must_match_the_channel(void)
{
    J_U32 dev = open_device(), ch = 0, n = 1, id = 0, fid = 0;
    PASSTHRU_MSG m, mask, pat;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(&m, 0, sizeof m);
    m.ProtocolID = CAN; m.DataSize = 12;
    mock_clear_tx();
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), ERR_MSG_PROTOCOL_ID,
             "a CAN message on an ISO15765 channel is refused");
    CHECK(!tx_contains("att6"), "and nothing goes to the cable");
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 100), ERR_MSG_PROTOCOL_ID,
             "the same for a periodic message");
    CHECK(!tx_contains("atm6"), "and nothing goes to the cable");

    memset(&mask, 0, sizeof mask); memset(&pat, 0, sizeof pat);
    mask.ProtocolID = CAN; pat.ProtocolID = 0;
    mask.DataSize = pat.DataSize = 4;
    CHECK_EQ(PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &pat, NULL, &fid),
             STATUS_NOERROR, "a mask or pattern's ProtocolID is ignored, as the vendor ignores it");
    {
        PASSTHRU_MSG fc;
        memset(&fc, 0, sizeof fc);
        fc.ProtocolID = CAN; fc.DataSize = 4;
        mask.ProtocolID = pat.ProtocolID = ISO15765;
        CHECK_EQ(PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &pat, &fc, &fid),
                 ERR_MSG_PROTOCOL_ID, "a flow-control message of another protocol is refused");
    }

    m.ProtocolID = ISO15765_CH1; n = 1;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), STATUS_NOERROR,
             "the J2534-2 twin of the channel's protocol is accepted");
    shut(dev);
}

/* A specific reason set deeper down must survive the entry point's fail(). */
static void specific_error_text_survives(void)
{
    J_U32 dev = open_device(), ch = 0, n = 1;
    PASSTHRU_MSG m;
    char err[80];

    PassThruConnect(dev, CAN, 0, 500000, &ch);
    memset(&m, 0, sizeof m);
    m.ProtocolID = CAN; m.DataSize = 3;
    CHECK_EQ(PassThruWriteMsgs(ch, &m, &n, 100), ERR_INVALID_MSG, "a 3-byte CAN message is refused");
    PassThruGetLastError(err);
    CHECK(strstr(err, "range") != NULL, "GetLastError keeps the specific reason, got \"%s\"", err);
    shut(dev);
}

/* K is shared by channels 3 and 4, L by 7 and 8. The firmware refuses the
 * second with `are 3` (PROTOCOL.md section 5); the standard's code for a
 * line in use is ERR_CHANNEL_IN_USE, and nothing need reach the cable. */
static void protocols_sharing_a_line_exclude_each_other(void)
{
    J_U32 dev = open_device(), k = 0, other = 0;

    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &k), STATUS_NOERROR, "ISO9141 on K");
    mock_clear_tx();
    CHECK_EQ(PassThruConnect(dev, ISO14230, 0, 10400, &other), ERR_CHANNEL_IN_USE,
             "ISO14230 while ISO9141 holds K");
    CHECK(!tx_contains("ato4"), "and the cable is not asked");
    CHECK_EQ(PassThruConnect(dev, ISO9141_CH2, 0, 10400, &other), STATUS_NOERROR, "the L line is free");
    CHECK_EQ(PassThruConnect(dev, ISO14230_CH2, 0, 10400, &k), ERR_CHANNEL_IN_USE,
             "ISO14230 on L while ISO9141 holds L");
    shut(dev);
}

/* PROTOCOL.md section 10: the firmware accepts an interval of 0 and never
 * sends the message. Reporting success for that would be a lie. */
static void zero_interval_is_refused(void)
{
    J_U32 dev = open_device(), ch = 0, id = 0;
    PASSTHRU_MSG m;

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    memset(&m, 0, sizeof m);
    m.ProtocolID = ISO15765; m.DataSize = 6;
    mock_clear_tx();
    CHECK_EQ(PassThruStartPeriodicMsg(ch, &m, &id, 0), ERR_INVALID_TIME_INTERVAL,
             "an interval of 0 is refused");
    CHECK(!tx_contains("atm6"), "and nothing goes to the cable");
    shut(dev);
}

/* The K-line echo measured on the bench (PROTOCOL.md 7.9): a loopback START
 * with the timestamp alone, the bytes without one, a loopback END with the
 * timestamp. Delivered as Tactrix's DLL delivers it (read from its code): a
 * START_OF_MESSAGE indication with no data, then the echoed message marked as
 * our own. No TX_DONE: J2534-1 defines it for ISO 15765 only, and the
 * firmware sends no 0x10 on K-line. */
static void kline_echo_is_an_indication_and_a_message(void)
{
    J_U32 dev = open_device(), ch = 0, count = 4;
    PASSTHRU_MSG got[4];

    PassThruConnect(dev, ISO9141, 0, 10400, &ch);
    {
        const uint8_t a[] = { 'a','r','3', 0x05, 0xA0, 0x22,0xA6,0xCB,0x63 };
        const uint8_t b[] = { 'a','r','3', 0x06, 0x20, 0x68,0x6A,0xF1,0x01,0x00 };
        const uint8_t c[] = { 'a','r','3', 0x05, 0x60, 0x22,0xA7,0x28,0xB2 };
        mock_push(a, sizeof a); mock_push(b, sizeof b); mock_push(c, sizeof c);
    }
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 300), ERR_TIMEOUT, "K-line echo read");
    CHECK_EQ(count, 2, "the START indication, then the echoed message");
    CHECK_EQ(got[0].RxStatus, START_OF_MESSAGE, "a START_OF_MESSAGE indication, as the vendor delivers");
    CHECK_EQ(got[0].DataSize, 0, "with no data");
    CHECK_EQ(got[1].RxStatus, TX_MSG_TYPE, "the echo is marked as our own transmit");
    CHECK_EQ(got[1].DataSize, 5, "the five K-line bytes");
    CHECK_EQ(got[1].Data[0], 0x68, "intact");
    shut(dev);
}

/* Close while another thread issues commands: that thread must get a return
 * code, never touch a freed transport. Under ASAN this catches the
 * use-after-free the old ordering allowed. */
static long g_hammer_bad;
static void *hammer_commands(void *arg)
{
    J_U32 dev = *(J_U32 *)arg, v = 0;
    int i;
    for (i = 0; i < 5000; i++) {
        long rc = PassThruIoctl(dev, READ_VBATT, NULL, &v);
        if (rc == STATUS_NOERROR) continue;
        if (rc != ERR_DEVICE_NOT_CONNECTED && rc != ERR_INVALID_DEVICE_ID) g_hammer_bad = rc;
        break;
    }
    return NULL;
}

static void close_during_commands_is_safe(void)
{
    J_U32 dev = open_device();
    pthread_t t;
    g_hammer_bad = 0;
    pthread_create(&t, NULL, hammer_commands, &dev);
    sleep_us(20000);
    CHECK_EQ(PassThruClose(dev), STATUS_NOERROR, "Close while another thread issues commands");
    pthread_join(t, NULL);
    CHECK_EQ(g_hammer_bad, 0, "the other thread saw only success or a closed-device code");
    op_device_set_factory(NULL);
}

/* The only five-baud reply measured on a cable (Aiden-korbs, HDS on a Honda)
 * came from an unnumbered `atw`; whether the firmware echoes the number on
 * `arw` is unmeasured, so both forms must be accepted. */
static void unnumbered_arw_responder(const char *line, size_t len,
                                     const uint8_t *payload, size_t payload_len)
{
    char buf[64];
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) mock_push_str("ari main code version : 1.17.4877\r\n");
    else if (strncmp(buf, "atw", 3) == 0) mock_push_str("arw3 85 8\r\n");
    else if (strncmp(buf, "atv", 3) == 0) mock_push_reply("are 119");
    else mock_push_reply("aro");
}

static void five_baud_reply_without_a_number(void)
{
    J_U32 dev = 0, ch = 0;
    unsigned char addr = 0x33, keys[8];
    SBYTE_ARRAY in, out;
    char err[80];

    mock_reset();
    mock_set_responder(unnumbered_arw_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "Open");
    CHECK_EQ(PassThruConnect(dev, ISO9141, 0, 10400, &ch), STATUS_NOERROR, "Connect ISO9141");
    in.NumOfBytes = 1; in.BytePtr = &addr;
    out.NumOfBytes = sizeof keys; out.BytePtr = keys;
    CHECK_EQ(PassThruIoctl(ch, FIVE_BAUD_INIT, &in, &out), STATUS_NOERROR,
             "an unnumbered arw is the init's answer");
    CHECK_EQ(out.NumOfBytes, 2, "two key bytes");
    CHECK(keys[0] == 85 && keys[1] == 8, "the key bytes");

    /* J2534-1 Figure 27: the output array is required; nothing goes to the
     * bus without somewhere to put the answer. */
    mock_clear_tx();
    CHECK_EQ(PassThruIoctl(ch, FIVE_BAUD_INIT, &in, NULL), ERR_NULL_PARAMETER,
             "FIVE_BAUD_INIT without an output array");
    CHECK(!tx_contains("atw"), "and no init is started");

    /* A device code this build has no name for is still reported by number. */
    CHECK_EQ(PassThruSetProgrammingVoltage(dev, 12, 12000), ERR_OEM_VOLTAGE_TOO_HIGH,
             "the cable's own code passes through");
    PassThruGetLastError(err);
    CHECK(strstr(err, "ERR_OEM_VOLTAGE_TOO_HIGH") != NULL,
          "and is named, got \"%s\"", err);
    shut(dev);
}

/* An init reply carries no usable number, so it is matched to the command by
 * kind instead: only a pending `aty`/`atw` may claim one. A late `ary` from
 * an earlier init must not become the answer to a filter command. */
static char g_stray_arf[64];
static void *stray_init_then_arf(void *arg)
{
    (void)arg;
    /* After the command is on the wire and its caller is waiting: the stale
     * init reply, then the real one. */
    sleep_us(20000);
    mock_push_str("ary6 3\r\n");
    mock_push("\xc1\xef\x8f", 3);
    sleep_us(50000);
    mock_push_str(g_stray_arf);
    return NULL;
}

static void stray_init_responder(const char *line, size_t len,
                                 const uint8_t *payload, size_t payload_len)
{
    char buf[64];
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    unsigned ch = 0;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) { mock_push_str("ari main code version : 1.17.4877\r\n"); return; }
    if (strncmp(buf, "atf", 3) == 0 && sscanf(buf + 3, "%u", &ch) == 1) {
        const char *sp = strrchr(buf, ' ');
        pthread_t t;
        snprintf(g_stray_arf, sizeof g_stray_arf, "arf%u 0 %s\r\n", ch, sp ? sp + 1 : "");
        pthread_create(&t, NULL, stray_init_then_arf, NULL);
        pthread_detach(t);
        return;
    }
    mock_push_reply("aro");
}

static void stray_init_reply_is_not_a_filter_reply(void)
{
    J_U32 dev = 0, ch = 0, fid = 99;
    PASSTHRU_MSG mask, pat;

    mock_reset();
    mock_set_responder(stray_init_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "Open");
    CHECK_EQ(PassThruConnect(dev, ISO15765, 0, 500000, &ch), STATUS_NOERROR, "Connect");
    memset(&mask, 0, sizeof mask); memset(&pat, 0, sizeof pat);
    mask.ProtocolID = pat.ProtocolID = ISO15765;
    mask.DataSize = pat.DataSize = 4;
    CHECK_EQ(PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &pat, NULL, &fid), STATUS_NOERROR,
             "the filter's own reply is taken, not the stray init reply");
    CHECK_EQ(fid, 0, "filter id from the arf");
    shut(dev);
}

/* Tactrix's DLL requires the echoed number on `ary` and `arw` (read from its
 * code, 2026-10-07), so the firmware sends it; a stale numbered init reply is
 * dropped like any other stale reply. */
static char g_stale_line[48], g_real_line[48];
static int  g_stale_raw;
static void *stale_then_real(void *arg)
{
    (void)arg;
    sleep_us(20000);
    mock_push_str(g_stale_line);
    if (g_stale_raw) mock_push("\x01\x02\x03", 3);
    sleep_us(50000);
    mock_push_str(g_real_line);
    if (g_stale_raw) mock_push("\xc1\xef\x8f", 3);
    return NULL;
}

static void stale_init_responder(const char *line, size_t len,
                                 const uint8_t *payload, size_t payload_len)
{
    char buf[64];
    size_t copy = len < sizeof buf - 1 ? len : sizeof buf - 1;
    const char *sp; unsigned long seq = 0; unsigned ch = 0;
    pthread_t t;
    (void)payload; (void)payload_len;
    memcpy(buf, line, copy); buf[copy] = '\0';
    if (strncmp(buf, "ati", 3) == 0) { mock_push_str("ari main code version : 1.17.4877\r\n"); return; }
    sp = strrchr(buf, ' ');
    if (sp != NULL) seq = strtoul(sp + 1, NULL, 10);
    if (strncmp(buf, "aty", 3) == 0 && sscanf(buf + 3, "%u", &ch) == 1) {
        snprintf(g_stale_line, sizeof g_stale_line, "ary%u 3 %lu\r\n", ch, seq - 1);
        snprintf(g_real_line, sizeof g_real_line, "ary%u 3 %lu\r\n", ch, seq);
        g_stale_raw = 1;
        pthread_create(&t, NULL, stale_then_real, NULL); pthread_detach(t);
        return;
    }
    if (strncmp(buf, "atw", 3) == 0 && sscanf(buf + 3, "%u", &ch) == 1) {
        snprintf(g_stale_line, sizeof g_stale_line, "arw%u 1 2 %lu\r\n", ch, seq - 1);
        snprintf(g_real_line, sizeof g_real_line, "arw%u 85 8 %lu\r\n", ch, seq);
        g_stale_raw = 0;
        pthread_create(&t, NULL, stale_then_real, NULL); pthread_detach(t);
        return;
    }
    mock_push_reply("aro");
}

static void stale_numbered_init_replies_are_dropped(void)
{
    J_U32 dev = 0, ch = 0;
    unsigned char addr = 0x33, keys[8];
    SBYTE_ARRAY in, out;
    PASSTHRU_MSG req, rsp;

    mock_reset();
    mock_set_responder(stale_init_responder);
    op_device_set_factory(mock_open);
    CHECK_EQ(PassThruOpen(NULL, &dev), STATUS_NOERROR, "Open");
    CHECK_EQ(PassThruConnect(dev, ISO14230, 0, 10400, &ch), STATUS_NOERROR, "Connect ISO14230");
    memset(&req, 0, sizeof req); memset(&rsp, 0, sizeof rsp);
    req.ProtocolID = ISO14230; req.DataSize = 4;
    CHECK_EQ(PassThruIoctl(ch, FAST_INIT, &req, &rsp), STATUS_NOERROR, "FAST_INIT");
    CHECK(rsp.DataSize == 3 && rsp.Data[0] == 0xC1, "the reply with the right number is taken, not the stale one");
    in.NumOfBytes = 1; in.BytePtr = &addr;
    out.NumOfBytes = sizeof keys; out.BytePtr = keys;
    CHECK_EQ(PassThruIoctl(ch, FIVE_BAUD_INIT, &in, &out), STATUS_NOERROR, "FIVE_BAUD_INIT");
    CHECK(out.NumOfBytes == 2 && keys[0] == 85 && keys[1] == 8, "the numbered arw is taken, the stale one dropped");
    shut(dev);
}

/* Status bit 0x08 is unmeasured: Tactrix's DLL would deliver nothing, a
 * third party has logged it on a CAN transmit indication. Until a capture
 * settles it, every such frame is delivered as if the bit were clear. On
 * K-line a 0x10 frame is data, as the DLL reads it. */
static void unmeasured_status_bits_are_delivered(void)
{
    J_U32 dev = open_device(), can = 0, k = 0, count = 4;
    PASSTHRU_MSG got[4];

    PassThruConnect(dev, CAN, 0, 500000, &can);
    PassThruConnect(dev, ISO9141, 0, 10400, &k);
    {
        const uint8_t f[] = { 'a','r','5', 0x09, 0x18, 0,0,0,1, 0x00,0x00,0x07,0xE0 };
        const uint8_t g[] = { 'a','r','5', 0x0D, 0x08, 0,0,0,2, 0x00,0x00,0x07,0xE8, 0x55,0x66,0x77,0x88 };
        mock_push(f, sizeof f); mock_push(g, sizeof g);
    }
    CHECK_EQ(PassThruReadMsgs(can, got, &count, 200), ERR_TIMEOUT, "CAN read");
    CHECK_EQ(count, 2, "a 0x18 transmit indication and a 0x08 frame are both delivered");
    CHECK_EQ(got[0].RxStatus, TX_MSG_TYPE | TX_DONE, "the indication keeps its meaning");
    CHECK_EQ(got[1].Data[4], 0x55, "the frame keeps its data");
    {
        const uint8_t a[] = { 'a','r','3', 0x05, 0x80, 0,0,0,1 };
        const uint8_t b[] = { 'a','r','3', 0x05, 0x10, 0x68,0x6A,0xF1,0x01 };
        const uint8_t c[] = { 'a','r','3', 0x05, 0x40, 0,0,0,2 };
        mock_push(a, sizeof a); mock_push(b, sizeof b); mock_push(c, sizeof c);
    }
    count = 4;
    CHECK_EQ(PassThruReadMsgs(k, got, &count, 200), ERR_TIMEOUT, "K-line read");
    CHECK_EQ(count, 2, "START indication and the message");
    CHECK_EQ(got[1].RxStatus, 0, "a K-line 0x10 frame is data, not a transmit indication");
    CHECK_EQ(got[1].DataSize, 4, "its four bytes are the message");
    CHECK_EQ(got[1].Data[0], 0x68, "intact");
    shut(dev);
}

/* ISO 15765 extended addressing: status bit 0x04 marks it and the header is
 * five bytes, repeated on every chunk (Tactrix's DLL, read from its code). */
static void extended_addressing_is_marked(void)
{
    J_U32 dev = open_device(), ch = 0, count = 4;
    PASSTHRU_MSG got[4];

    PassThruConnect(dev, ISO15765, 0, 500000, &ch);
    {
        const uint8_t a[] = { 'a','r','6', 0x0A, 0x84, 0,0,0,1, 0x00,0x00,0x07,0xE8, 0xF1 };
        const uint8_t b[] = { 'a','r','6', 0x0C, 0x04, 0,0,0,2, 0x00,0x00,0x07,0xE8, 0xF1, 0x11,0x22 };
        const uint8_t c[] = { 'a','r','6', 0x0C, 0x44, 0,0,0,3, 0x00,0x00,0x07,0xE8, 0xF1, 0x33,0x44 };
        mock_push(a, sizeof a); mock_push(b, sizeof b); mock_push(c, sizeof c);
    }
    CHECK_EQ(PassThruReadMsgs(ch, got, &count, 300), ERR_TIMEOUT, "extended read");
    CHECK_EQ(count, 2, "indication and message");
    CHECK_EQ(got[0].RxStatus, ISO15765_FIRST_FRAME | ISO15765_ADDR_TYPE, "START indication marks the address type");
    CHECK_EQ(got[0].DataSize, 5, "with the five-byte header");
    CHECK_EQ(got[1].RxStatus, ISO15765_ADDR_TYPE, "the message marks the address type");
    CHECK_EQ(got[1].DataSize, 9, "header once, then both chunks' data");
    CHECK(got[1].Data[4] == 0xF1 && got[1].Data[5] == 0x11 && got[1].Data[7] == 0x33, "the five-byte header is stripped from the continuation");
    shut(dev);
}

/* A Timeout of 0 gives the cable 50 ms to get a raw CAN frame onto the bus
 * and 1 s for the other protocols, as Tactrix's DLL does (read from its
 * code). */
static void timeout_zero_bus_budget(void)
{
    J_U32 dev = open_device(), can = 0, iso = 0, n = 1;
    PASSTHRU_MSG m;

    PassThruConnect(dev, CAN, 0, 500000, &can);
    PassThruConnect(dev, ISO15765, 0, 500000, &iso);
    memset(&m, 0, sizeof m);
    m.ProtocolID = CAN; m.DataSize = 8;
    mock_clear_tx();
    CHECK_EQ(PassThruWriteMsgs(can, &m, &n, 0), STATUS_NOERROR, "CAN write, Timeout 0");
    CHECK(tx_contains("att5 8 0 50000\r\n"), "50 ms budget for raw CAN");
    m.ProtocolID = ISO15765; m.DataSize = 6; n = 1;
    mock_clear_tx();
    CHECK_EQ(PassThruWriteMsgs(iso, &m, &n, 0), STATUS_NOERROR, "ISO15765 write, Timeout 0");
    CHECK(tx_contains("att6 6 0 1000000\r\n"), "1 s budget for ISO 15765");
    {
        J_U32 jack = 0;
        CHECK_EQ(PassThruConnect(dev, ISO9141_CH3, 0, 9600, &jack), STATUS_NOERROR, "the jack");
        m.ProtocolID = ISO9141_CH3; m.DataSize = 3; n = 1;
        mock_clear_tx();
        CHECK_EQ(PassThruWriteMsgs(jack, &m, &n, 0), STATUS_NOERROR, "jack write, Timeout 0");
        CHECK(tx_contains("att9 3 0 0\r\n"), "no budget on the jack, as the vendor sends");
    }
    shut(dev);
}

void test_j2534(void)
{
    SUITE("J2534 entry points");
    stale_numbered_init_replies_are_dropped();
    unmeasured_status_bits_are_delivered();
    extended_addressing_is_marked();
    timeout_zero_bus_budget();
    stray_init_reply_is_not_a_filter_reply();
    five_baud_reply_without_a_number();
    clear_tx_buffer_keeps_received();
    device_loss_is_reported();
    message_protocol_must_match_the_channel();
    specific_error_text_survives();
    protocols_sharing_a_line_exclude_each_other();
    zero_interval_is_refused();
    kline_echo_is_an_indication_and_a_message();
    close_during_commands_is_safe();
    stalled_cable_is_named();
    sequence_numbers_are_matched();
    long_reply_tail_keeps_the_number();
    calls_are_recorded();
    null_parameters();
    connect_and_channels();
    device_absent();
    filters();
    ioctls();
    config_lists_go_through();
    read_version();
    last_error_is_useful();
    receive_path();
    iso15765_loopback_echo();
    filter_takes_flow_control_flags();
    kline_init_ioctls();
    kline_init_failure();
    timeouts_are_honoured();
    transport_failures_propagate();
    close_wakes_a_blocked_read();
    periodic_is_firmware_scheduled();
    programming_voltage();
    kline_pins_are_not_grounded_under_a_channel();
    one_pin_carries_voltage();
    periodic_limit_is_per_channel();
    sniff_mode_is_passed_through();
    j2534_2_channels();
    late_reply_is_not_reused();
    write_timeout_is_a_call_budget();
    queue_overrun_is_reported();
    large_backlog_is_kept_in_order();
}
