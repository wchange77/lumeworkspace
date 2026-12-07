// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class AirPlayProtocolTest {
    @Test fun parsesReadyEventWithTxtMapsAndHubPublicKey() {
        val line = """{"event":"ready","name":"LumeBox","raop_name":"024C554D4501@LumeBox","port":35005,"tile_id":9001,"hub_public_key":"abc123==","airplay_txt":{"deviceid":"02:4c:55:4d:45:01","features":"0x5A7FFEE6,0x0","pw":"false"},"raop_txt":{"ch":"2","vs":"220.68","am":"AppleTV3,2"}}"""
        val ev = parseAirPlayEvent(line) as AirPlayEvent.Ready
        assertEquals("LumeBox", ev.name)
        assertEquals("024C554D4501@LumeBox", ev.raopName)
        assertEquals(35005, ev.port)
        assertEquals(9001, ev.tileId)
        assertEquals("abc123==", ev.hubPublicKey)
        assertEquals("0x5A7FFEE6,0x0", ev.airplayTxt["features"])
        assertEquals("false", ev.airplayTxt["pw"])
        assertEquals("220.68", ev.raopTxt["vs"])
        assertEquals("AppleTV3,2", ev.raopTxt["am"])
    }

    @Test fun parsesPinClientResizeAndDisconnectEvents() {
        assertEquals(AirPlayEvent.Pin("4821"), parseAirPlayEvent("""{"event":"pin","code":"4821"}"""))
        assertEquals(
            AirPlayEvent.Client("Alice's \"iPhone\"", "iPhone17,2", "AA:BB:CC:DD:EE:FF", epoch = 7L),
            parseAirPlayEvent("""{"event":"client","epoch":7,"did":"AA:BB:CC:DD:EE:FF","name":"Alice's \"iPhone\"","model":"iPhone17,2"}"""),
        )
        assertEquals(AirPlayEvent.Connected(epoch = 3L), parseAirPlayEvent("""{"event":"connected","epoch":3}"""))
        assertEquals(
            AirPlayEvent.Resized(1170, 2532, "h264", epoch = 7L),
            parseAirPlayEvent("""{"event":"resized","epoch":7,"width":1170,"height":2532,"codec":"h264"}"""),
        )
        assertEquals(AirPlayEvent.Disconnected, parseAirPlayEvent("""{"event":"disconnected"}"""))
        assertEquals(AirPlayEvent.Evicted, parseAirPlayEvent("""{"event":"evicted"}"""))
    }

    @Test fun connectedBeforeClientPreservesPhaseAndRequiresFailClosedConsent() {
        val ready = AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = false,
            running = true,
            phase = AirPlayPhase.READY,
            displayName = "LumeBox",
        )

        // 1. Connected arrives first: stays fail-closed, records epoch, and does NOT bump clientSeq yet.
        val afterConn = reduceAirPlayEvent(ready, 0L, false, pinRequired = false, "LumeBox", AirPlayEvent.Connected(epoch = 1L))
        assertEquals(AirPlayPhase.CONNECTED, afterConn.status.phase)
        assertTrue(afterConn.status.connected)
        assertEquals(0L, afterConn.clientSeq)
        assertEquals(0L, afterConn.status.clientSeq)
        assertEquals(1L, afterConn.clientEpoch)
        assertFalse(afterConn.approved)
        assertTrue(afterConn.sendZeroPort)

        // 2. Client arrives after Connected with did/name/model: bumps clientSeq, tracks epoch, keeps CONNECTED phase.
        val afterClient = reduceAirPlayEvent(
            afterConn.status,
            afterConn.clientSeq,
            afterConn.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Living Room iPhone", model = "iPhone17,2", deviceId = "02:11:22:33:44:55", epoch = 2L),
        )
        assertEquals(AirPlayPhase.CONNECTED, afterClient.status.phase)
        assertTrue(afterClient.status.connected)
        assertEquals(1L, afterClient.clientSeq)
        assertEquals(1L, afterClient.status.clientSeq)
        assertEquals(2L, afterClient.clientEpoch)
        assertEquals("02:11:22:33:44:55", afterClient.status.clientDeviceId)
        assertEquals("Living Room iPhone", afterClient.status.clientName)
        assertEquals("iPhone17,2", afterClient.status.clientModel)
        // P0-1: Self-asserted open-LAN Client (without verified Ed25519 pk_fp) is strictly non-rememberable.
        assertFalse(afterClient.status.clientRememberable)
        assertEquals(AuthStrength.NONE, afterClient.status.clientAuthStrength)
        assertNull(afterClient.status.clientVerifiedPkFp)
        assertFalse(afterClient.approved)
        assertTrue(afterClient.sendZeroPort)

        // 3. Evicted clears client state, zeros port, and requests process restart to sever RAOP.
        val afterEvict = reduceAirPlayEvent(
            afterClient.status,
            afterClient.clientSeq,
            currentApproved = true,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Evicted,
        )
        assertEquals(AirPlayPhase.READY, afterEvict.status.phase)
        assertFalse(afterEvict.status.connected)
        assertFalse(afterEvict.approved)
        assertTrue(afterEvict.sendZeroPort)
        assertTrue(afterEvict.refreshHub)
        assertTrue(afterEvict.restartProcess)
        assertEquals(0L, afterEvict.clientEpoch)
        assertNull(afterEvict.status.clientDeviceId)
        assertEquals(0L, afterEvict.status.clientSeq)
    }

    @Test fun clientBeforeConnectedAdvancesSeqAndEpochForReevaluation() {
        val ready = AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = false,
            running = true,
            phase = AirPlayPhase.READY,
            displayName = "LumeBox",
        )
        val afterClient = reduceAirPlayEvent(
            ready,
            0L,
            false,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Studio iPad", model = "iPad14,5", deviceId = "02:AA:BB:CC:DD:EE", epoch = 1L),
        )
        assertEquals(1L, afterClient.status.clientSeq)
        assertEquals(1L, afterClient.clientEpoch)

        val afterConn = reduceAirPlayEvent(
            afterClient.status,
            afterClient.clientSeq,
            currentApproved = true,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Connected(epoch = 2L),
        )
        assertEquals(AirPlayPhase.CONNECTED, afterConn.status.phase)
        assertEquals(2L, afterConn.status.clientSeq)
        assertEquals(2L, afterConn.clientEpoch)
        assertFalse(afterConn.approved)
        assertTrue(afterConn.sendZeroPort)
        assertEquals("02:AA:BB:CC:DD:EE", afterConn.status.clientDeviceId)
    }

    @Test fun resizedWithoutClientProducesNonRememberableFallbackPrompt() {
        val conn = reduceAirPlayEvent(
            AirPlayStatus(available = true, enabled = true, running = true, phase = AirPlayPhase.READY),
            0L,
            false,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Connected(epoch = 1L),
        )
        val resized = reduceAirPlayEvent(
            conn.status,
            conn.clientSeq,
            conn.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Resized(1920, 1080, "h264", epoch = 1L),
        )
        assertEquals(AirPlayPhase.STREAMING, resized.status.phase)
        assertEquals(1L, resized.status.clientSeq)
        assertEquals(1L, resized.clientEpoch)
        assertFalse(resized.status.clientRememberable)
        assertTrue(resized.sendZeroPort)
        assertFalse(resized.approved)

        // When Client later reports self-asserted identity (unverified), stays fail-closed non-rememberable.
        val identified = reduceAirPlayEvent(
            resized.status,
            resized.clientSeq,
            resized.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Travel iPhone", model = "iPhone16,1", deviceId = "02:55:66:77:88:99", epoch = 2L),
        )
        assertEquals(AirPlayPhase.STREAMING, identified.status.phase)
        assertEquals(2L, identified.status.clientSeq)
        assertEquals(2L, identified.clientEpoch)
        assertFalse(identified.status.clientRememberable)
        assertEquals(AuthStrength.NONE, identified.status.clientAuthStrength)
        assertFalse(identified.approved)

        // Only after Ed25519 client_verified arrives does clientRememberable become true!
        val fp = "0123456789abcdef".repeat(4)
        val verified = reduceAirPlayEvent(
            identified.status,
            identified.clientSeq,
            identified.approved,
            pinRequired = true,
            "LumeBox",
            AirPlayEvent.ClientVerified(pkFp = fp, deviceId = "02:55:66:77:88:99", name = "Travel iPhone", epoch = 2L),
        )
        assertEquals(3L, verified.status.clientSeq)
        assertEquals(2L, verified.clientEpoch)
        assertEquals(fp, verified.status.clientVerifiedPkFp)
        assertEquals(AuthStrength.CRYPTOGRAPHIC, verified.status.clientAuthStrength)
        assertTrue(verified.status.clientRememberable)
        assertFalse(verified.approved)
        assertTrue(verified.sendZeroPort)
    }

    @Test fun parsesClientVerifiedAndRejectsSpoofedAuthStrengthWithoutPkFp() {
        val fp = "abcdef0123456789".repeat(4)
        val verifiedEv = parseAirPlayEvent(
            """{"event":"client_verified","epoch":9,"pk_fp":"$fp","did":"02:11:22:33:44:55","name":"Paired Phone","auth_strength":"cryptographic"}""",
        ) as AirPlayEvent.ClientVerified
        assertEquals(fp, verifiedEv.pkFp)
        assertEquals(9L, verifiedEv.epoch)
        assertEquals("Paired Phone", verifiedEv.name)

        // Reject client_verified with missing/bad pk_fp or non-cryptographic strength.
        assertNull(parseAirPlayEvent("""{"event":"client_verified","epoch":9,"pk_fp":"short","auth_strength":"cryptographic"}"""))
        assertNull(parseAirPlayEvent("""{"event":"client_verified","epoch":9,"pk_fp":"$fp","auth_strength":"none"}"""))

        // Spoofed client event claiming auth_strength=cryptographic WITHOUT valid pk_fp downgrades to NONE.
        val downgraded = parseAirPlayEvent(
            """{"event":"client","epoch":2,"did":"02:11:22:33:44:55","name":"Fake","model":"iPhone","auth_strength":"cryptographic"}""",
        ) as AirPlayEvent.Client
        assertEquals(AuthStrength.NONE, downgraded.authStrength)
        assertEquals("", downgraded.verifiedPkFp)

        // P2-1: Duplicate Connected for the active verified epoch MUST NOT wipe verifiedPkFp or approval!
        val activeVerified = AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = true,
            running = true,
            connected = true,
            phase = AirPlayPhase.STREAMING,
            displayName = "LumeBox",
            clientDeviceId = "02:11:22:33:44:55",
            clientVerifiedPkFp = fp,
            clientAuthStrength = AuthStrength.CRYPTOGRAPHIC,
            clientName = "Paired Phone",
            clientSeq = 3L,
            clientEpoch = 9L,
            clientRememberable = true,
            width = 1920,
            height = 1080,
        )
        val dupConn = reduceAirPlayEvent(
            activeVerified,
            currentSeq = 3L,
            currentApproved = true,
            pinRequired = true,
            displayName = "LumeBox",
            event = AirPlayEvent.Connected(epoch = 9L),
        )
        assertEquals(fp, dupConn.status.clientVerifiedPkFp)
        assertEquals(AuthStrength.CRYPTOGRAPHIC, dupConn.status.clientAuthStrength)
        assertTrue(dupConn.status.clientRememberable)
        assertTrue(dupConn.approved)
        assertFalse(dupConn.sendZeroPort)
        assertEquals(AirPlayPhase.STREAMING, dupConn.status.phase)
    }

    @Test fun parsesAndValidatesVideoUrlEventsAndClearsOnDisconnect() {
        val playEv = parseAirPlayEvent(
            """{"event":"video_url","action":"play","url":"https://media.example.org/hls/stream.m3u8?t=1","pos":12.5,"rate":1.0,"epoch":4}""",
        ) as AirPlayEvent.VideoUrl
        assertEquals("play", playEv.action)
        assertEquals("https://media.example.org/hls/stream.m3u8?t=1", playEv.url)
        assertEquals(12.5, playEv.positionSec, 1e-6)
        assertEquals(1.0, playEv.rate, 1e-6)
        assertEquals(4L, playEv.epoch)

        val scrubEv = parseAirPlayEvent("""{"event":"video_url","action":"scrub","url":"","pos":45.25,"rate":1.0,"epoch":4}""") as AirPlayEvent.VideoUrl
        assertEquals("scrub", scrubEv.action)
        assertEquals("", scrubEv.url)
        assertEquals(45.25, scrubEv.positionSec, 1e-6)

        val rateEv = parseAirPlayEvent("""{"event":"video_url","action":"rate","url":"","pos":0.0,"rate":0.0,"epoch":4}""") as AirPlayEvent.VideoUrl
        assertEquals("rate", rateEv.action)
        assertEquals(0.0, rateEv.rate, 1e-6)

        val stopEv = parseAirPlayEvent("""{"event":"video_url","action":"stop","url":"","pos":0.0,"rate":0.0,"epoch":4}""") as AirPlayEvent.VideoUrl
        assertEquals("stop", stopEv.action)

        // Reject unsafe schemes, control chars, whitespace, SSRF targets, obfuscated IPs, bad ports/authority chars.
        assertFalse(isValidAirPlayVideoUrl("file:///etc/passwd"))
        assertFalse(isValidAirPlayVideoUrl("rtsp://example.org/live"))
        assertFalse(isValidAirPlayVideoUrl("http://example.org/a b"))
        assertFalse(isValidAirPlayVideoUrl("https://example.org/a\r\nb"))
        assertFalse(isValidAirPlayVideoUrl("https:///missing-host"))
        assertFalse(isValidAirPlayVideoUrl("https://example.org/" + "a".repeat(MAX_AIRPLAY_VIDEO_URL_LEN)))
        assertFalse(isValidAirPlayVideoUrl("http://localhost/admin"))
        assertFalse(isValidAirPlayVideoUrl("https://LOCALHOST:8080/a"))
        assertFalse(isValidAirPlayVideoUrl("http://sub.localhost/a"))
        assertFalse(isValidAirPlayVideoUrl("http://localhost./a"))
        assertFalse(isValidAirPlayVideoUrl("http://127.0.0.1/a"))
        assertFalse(isValidAirPlayVideoUrl("http://127.255.0.1:8080/a"))
        assertFalse(isValidAirPlayVideoUrl("http://0.0.0.0/a"))
        assertFalse(isValidAirPlayVideoUrl("http://169.254.169.254/latest/meta-data/"))
        assertFalse(isValidAirPlayVideoUrl("http://[::1]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[::]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[fe80::1]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[fd00:ec2::254]/latest"))
        assertFalse(isValidAirPlayVideoUrl("http://[::ffff:127.0.0.1]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[::ffff:169.254.169.254]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[64:ff9b::127.0.0.1]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[2001:db8::1%25eth0]/a"))
        assertFalse(isValidAirPlayVideoUrl("http://127.1/a"))
        assertFalse(isValidAirPlayVideoUrl("http://0x7f000001/a"))
        assertFalse(isValidAirPlayVideoUrl("http://2130706433/a"))
        assertFalse(isValidAirPlayVideoUrl("http://0177.0.0.1/a"))
        assertFalse(isValidAirPlayVideoUrl("http://example.org:0/a"))
        assertFalse(isValidAirPlayVideoUrl("http://example.org:65536/a"))
        assertFalse(isValidAirPlayVideoUrl("http://example.org\\evil/a"))
        assertFalse(isValidAirPlayVideoUrl("http://example.org\"evil/a"))
        assertFalse(isValidAirPlayVideoUrl("http://example.org<evil>/a"))
        assertFalse(isValidAirPlayVideoUrl("http://[2001:db8::1]garbage/a"))
        assertTrue(isValidAirPlayVideoUrl("http://203.0.113.10:8080/video.mp4"))
        assertTrue(isValidAirPlayVideoUrl("http://example.org:8080/video.mp4"))
        assertTrue(isValidAirPlayVideoUrl("https://[2001:db8::1]:8443/live.m3u8"))

        assertNull(parseAirPlayEvent("""{"event":"video_url","action":"play","url":"file:///etc/passwd","pos":0.0,"rate":1.0,"epoch":1}"""))
        assertNull(parseAirPlayEvent("""{"event":"video_url","action":"play","url":"rtsp://example.org/stream","pos":0.0,"rate":1.0,"epoch":1}"""))
        assertNull(parseAirPlayEvent("""{"event":"video_url","action":"play","url":"","pos":0.0,"rate":1.0,"epoch":1}"""))
        assertNull(parseAirPlayEvent("""{"event":"video_url","action":"exec","url":"https://example.org/v.mp4","pos":0.0,"rate":1.0,"epoch":1}"""))

        // Reducer tracks activeVideoUrl across play -> scrub -> stop and clears on disconnect/evict.
        val base = AirPlayStatus(
            available = true,
            enabled = true,
            running = true,
            connected = true,
            phase = AirPlayPhase.CONNECTED,
            displayName = "LumeBox",
            clientSeq = 1L,
            clientEpoch = 4L,
        )
        val playing = reduceAirPlayEvent(base, 1L, currentApproved = true, pinRequired = false, "LumeBox", playEv)
        assertEquals("https://media.example.org/hls/stream.m3u8?t=1", playing.status.activeVideoUrl)
        assertEquals("play", playing.status.videoUrlAction)
        assertTrue(playing.approved)

        val scrubbed = reduceAirPlayEvent(playing.status, 1L, currentApproved = true, pinRequired = false, "LumeBox", scrubEv)
        assertEquals("https://media.example.org/hls/stream.m3u8?t=1", scrubbed.status.activeVideoUrl)
        assertEquals("scrub", scrubbed.status.videoUrlAction)

        val stopped = reduceAirPlayEvent(scrubbed.status, 1L, currentApproved = true, pinRequired = false, "LumeBox", stopEv)
        assertNull(stopped.status.activeVideoUrl)
        assertEquals("stop", stopped.status.videoUrlAction)

        val afterDisconnect = reduceAirPlayEvent(playing.status, 1L, currentApproved = true, pinRequired = false, "LumeBox", AirPlayEvent.Disconnected)
        assertNull(afterDisconnect.status.activeVideoUrl)
        assertNull(afterDisconnect.status.videoUrlAction)
    }

    @Test fun clientWithoutVerifiedDeviceIdStaysNonRememberable() {
        val ready = AirPlayStatus(available = true, enabled = true, running = true, phase = AirPlayPhase.READY)
        val nameOnly = reduceAirPlayEvent(
            ready,
            0L,
            false,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Guest Phone", model = "iPhone17,2", deviceId = "", epoch = 1L),
        )
        assertFalse(nameOnly.status.clientRememberable)
        assertNull(nameOnly.status.clientDeviceId)
        assertEquals(1L, nameOnly.clientSeq)
        assertEquals(1L, nameOnly.clientEpoch)
    }

    @Test fun rejectsMalformedOrOutOfRangeEvents() {
        assertNull(parseAirPlayEvent("not json"))
        assertNull(parseAirPlayEvent("""{"event":"ready","name":"LumeBox","raop_name":"X","port":0}"""))
        assertNull(parseAirPlayEvent("""{"event":"resized","width":0,"height":1080}"""))
        assertNull(parseAirPlayEvent("""{"event":"pin","code":""}"""))
    }

    @Test fun launcherArgsAlwaysDisableVideoUrlChannel() {
        for (pinRequired in listOf(false, true)) {
            for (handoff in listOf<String?>(null, "/data/user/0/box/handoff.sock")) {
                val args = airPlayLauncherArgs(
                    executable = "/lib/liblumeairplay.so",
                    name = "LumeBox",
                    mac = "02:4C:55:4D:45:01",
                    keyfile = "airplay.key",
                    trustedClientsFile = "trusted_clients.tsv",
                    hubKeyfile = "hub.key",
                    hubSocket = "bus.sock",
                    pinRequired = pinRequired,
                    streamHandoffSocket = handoff,
                    audioSocket = null,
                    mediaSocket = null,
                )
                assertTrue("video URL channel must stay off: $args", args.contains("--no-video-url"))
                assertTrue(args.contains("--consent"))
                assertEquals(if (pinRequired) "1" else "0", args[args.indexOf("--pin-mode") + 1])
            }
        }
    }

    @Test fun restartBackoffDoublesIsBoundedAndResetsAfterStableRun() {
        var failures = 0
        val delays = (1..8).map {
            val plan = airPlayRestartPlan(failures, ranMs = 500L)
            failures = plan.failures
            plan.delayMs
        }
        assertEquals(listOf(1_000L, 2_000L, 4_000L, 8_000L, 16_000L, 30_000L, 30_000L, 30_000L), delays)
        assertEquals(8, failures)

        // A process that ran long enough was healthy: its exit starts over at the shortest delay.
        assertEquals(AirPlayRestartPlan(1, 1_000L), airPlayRestartPlan(failures, AIRPLAY_RESTART_STABLE_MS))
        assertEquals(
            AirPlayRestartPlan(9, 30_000L),
            airPlayRestartPlan(failures, AIRPLAY_RESTART_STABLE_MS - 1),
        )

        // Out-of-range counts neither overflow the shift nor go below the base delay.
        assertEquals(AIRPLAY_RESTART_MAX_DELAY_MS, airPlayRestartPlan(Int.MAX_VALUE, ranMs = 0L).delayMs)
        assertEquals(AIRPLAY_RESTART_BASE_DELAY_MS, airPlayRestartPlan(-5, ranMs = 0L).delayMs)
    }

    @Test fun pinPromptSurvivesPreAuthDisconnectAndReconnectUntilVerifiedOrEvicted() {
        val ready = AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = true,
            running = true,
            phase = AirPlayPhase.READY,
            displayName = "LumeBox",
        )

        // 1. iPhone opens TCP #1 and calls /pair-pin-start -> emits Pin("4821").
        val conn1 = reduceAirPlayEvent(ready, 0L, false, pinRequired = true, "LumeBox", AirPlayEvent.Connected(epoch = 1L))
        val pin1 = reduceAirPlayEvent(conn1.status, conn1.clientSeq, conn1.approved, pinRequired = true, "LumeBox", AirPlayEvent.Pin("4821"))
        assertEquals(AirPlayPhase.PIN_PROMPT, pin1.status.phase)
        assertEquals("4821", pin1.status.pinCode)
        assertEquals(1L, pin1.status.pinSeq)
        assertFalse(pin1.status.connected)
        assertEquals("4  8  2  1", formatAirPlayPinDigits(pin1.status.pinCode!!))

        // 2. While user types PIN on iPhone, iOS closes TCP #1 (Disconnected) and opens TCP #2 (Connected) for /pair-setup-pin.
        //    PIN MUST remain visible across both events while staying fail-closed (approved=false, sendZeroPort=true).
        val afterDisc = reduceAirPlayEvent(pin1.status, pin1.clientSeq, pin1.approved, pinRequired = true, "LumeBox", AirPlayEvent.Disconnected)
        assertEquals(AirPlayPhase.PIN_PROMPT, afterDisc.status.phase)
        assertEquals("4821", afterDisc.status.pinCode)
        assertEquals(1L, afterDisc.status.pinSeq)
        assertFalse(afterDisc.status.connected)
        assertFalse(afterDisc.approved)
        assertTrue(afterDisc.sendZeroPort)

        val conn2 = reduceAirPlayEvent(afterDisc.status, afterDisc.clientSeq, afterDisc.approved, pinRequired = true, "LumeBox", AirPlayEvent.Connected(epoch = 2L))
        assertEquals(AirPlayPhase.PIN_PROMPT, conn2.status.phase)
        assertEquals("4821", conn2.status.pinCode)
        assertEquals(2L, conn2.clientEpoch)
        assertFalse(conn2.status.connected)
        assertFalse(conn2.approved)
        assertTrue(conn2.sendZeroPort)

        // 3. A second /pair-pin-start increments pinSeq even if the 4 digits repeat.
        val pin2 = reduceAirPlayEvent(conn2.status, conn2.clientSeq, conn2.approved, pinRequired = true, "LumeBox", AirPlayEvent.Pin("4821"))
        assertEquals(2L, pin2.status.pinSeq)

        // 4. Once Ed25519 pair-verify + SETUP completes (ClientVerified), PIN clears immediately and consent proceeds.
        val fp = "0123456789abcdef".repeat(4)
        val verified = reduceAirPlayEvent(
            pin2.status,
            pin2.clientSeq,
            pin2.approved,
            pinRequired = true,
            "LumeBox",
            AirPlayEvent.ClientVerified(pkFp = fp, deviceId = "02:11:22:33:44:55", name = "My iPhone", epoch = 2L),
        )
        assertEquals(AirPlayPhase.CONNECTING, verified.status.phase)
        assertNull(verified.status.pinCode)
        assertEquals(fp, verified.status.clientVerifiedPkFp)
        assertTrue(verified.status.clientRememberable)
        assertFalse(verified.approved)
        assertTrue(verified.sendZeroPort)

        // 5. Client, Resized, Evicted, Ready, or PIN-off Disconnected all clear pinCode immediately.
        val clearedByClient = reduceAirPlayEvent(
            pin2.status,
            pin2.clientSeq,
            pin2.approved,
            pinRequired = true,
            "LumeBox",
            AirPlayEvent.Client(name = "Guest", model = "iPhone", deviceId = "", epoch = 3L),
        )
        assertNull(clearedByClient.status.pinCode)

        val clearedByPinOffDisc = reduceAirPlayEvent(
            pin2.status,
            pin2.clientSeq,
            pin2.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Disconnected,
        )
        assertEquals(AirPlayPhase.READY, clearedByPinOffDisc.status.phase)
        assertNull(clearedByPinOffDisc.status.pinCode)
    }

    @Test fun formatsLocallyAdministeredUnicastMacAddress() {
        val mac = formatLocallyAdministeredMac(byteArrayOf(0x01, 0x4C, 0x55, 0x4D, 0x45, 0x09))
        assertEquals("02:4C:55:4D:45:09", mac)
        val mac2 = formatLocallyAdministeredMac(byteArrayOf(0xFF.toByte(), 0x00, 0x0A, 0x0B, 0x0C, 0x0D))
        assertTrue(mac2.startsWith("FE:"))
    }
}
