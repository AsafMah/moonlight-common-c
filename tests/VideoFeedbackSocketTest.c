#include "Limelight-internal.h"
#include "RtpCcfb.h"
#include <stdio.h>

#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s (socket error %d)\n", __LINE__, #expr, (int)LastSocketError()); return false; } } while (0)

static bool checkSocket(int family) {
    struct sockaddr_storage dest = { 0 };
    SOCKADDR_LEN len;
    if (family == AF_INET) {
        struct sockaddr_in* addr = (struct sockaddr_in*)&dest;
        addr->sin_family = AF_INET;
        addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        len = sizeof(*addr);
    }
    else {
        struct sockaddr_in6* addr = (struct sockaddr_in6*)&dest;
        addr->sin6_family = AF_INET6;
        addr->sin6_addr = in6addr_loopback;
        len = sizeof(*addr);
    }
    SOCKET rx = socket(family, SOCK_DGRAM, 0);
    SOCKET tx = socket(family, SOCK_DGRAM, 0);
    REQUIRE(rx != INVALID_SOCKET && tx != INVALID_SOCKET);
    REQUIRE(bind(rx, (struct sockaddr*)&dest, len) == 0);
    REQUIRE(getsockname(rx, (struct sockaddr*)&dest, &len) == 0);
    LI_ECN_READER reader;
    enableUdpEcn(rx, family, &reader);
    for (int mark = 0; mark < 4; mark++) {
#ifdef LC_WINDOWS
        // Winsock rejects application-originated CE. The wire fixture covers
        // that codepoint; the loopback sender can originate the other three.
        if (mark == 3) break;
#endif
        char byte = (char)mark;
#if defined(LC_WINDOWS) && defined(IP_ECN)
        if (reader.enabled) {
            GUID id = WSAID_WSASENDMSG;
            LPFN_WSASENDMSG sendMsg;
            DWORD bytes;
            REQUIRE(!WSAIoctl(tx, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id),
                              &sendMsg, sizeof(sendMsg), &bytes, NULL, NULL));
            union { WSACMSGHDR align; char bytes[WSA_CMSG_SPACE(sizeof(int))]; } control;
            WSABUF buf = { 1, &byte };
            WSAMSG msg = { 0 };
            msg.name = (struct sockaddr*)&dest;
            msg.namelen = len;
            msg.lpBuffers = &buf;
            msg.dwBufferCount = 1;
            msg.Control.buf = control.bytes;
            msg.Control.len = sizeof(control.bytes);
            WSACMSGHDR* c = WSA_CMSG_FIRSTHDR(&msg);
            c->cmsg_level = family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
            c->cmsg_type = family == AF_INET ? IP_ECN : IPV6_ECN;
            c->cmsg_len = WSA_CMSG_LEN(sizeof(mark));
            memcpy(WSA_CMSG_DATA(c), &mark, sizeof(mark));
            REQUIRE(!sendMsg(tx, &msg, 0, &bytes, NULL, NULL) && bytes == 1);
        }
        else
#endif
        {
#ifndef LC_WINDOWS
            int level = family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
            int option = family == AF_INET ? IP_TOS : IPV6_TCLASS;
            REQUIRE(!setsockopt(tx, level, option, (const char*)&mark, sizeof(mark)));
#endif
            REQUIRE(sendto(tx, &byte, 1, 0, (struct sockaddr*)&dest, len) == 1);
        }
        char received = -1;
        REQUIRE(recvUdpSocketEcn(rx, &received, 1, true, &reader) == 1 && received == byte);
        REQUIRE(reader.codepoint == (reader.enabled ? mark : 0));
    }
    printf("IPv%d ECN ancillary data %s\n", family == AF_INET ? 4 : 6, reader.enabled ? "verified" : "unavailable");
    closeSocket(tx);
    closeSocket(rx);
    return true;
}

static bool checkNegotiation(void) {
    AppVersionQuad[0] = 7;
    AppVersionQuad[1] = 1;
    AppVersionQuad[2] = 431;
    AppVersionQuad[3] = -1;
    NegotiatedVideoFormat = VIDEO_FORMAT_H264;
    RtspPortNumber = 48010;
    VideoPortNumber = 47998;
    AudioPacketDuration = 5;
    ((struct sockaddr_in*)&RemoteAddr)->sin_family = AF_INET;
    ((struct sockaddr_in*)&RemoteAddr)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    LiInitializeStreamConfiguration(&StreamConfig);
    StreamConfig.width = 1280;
    StreamConfig.height = 720;
    StreamConfig.fps = 60;
    StreamConfig.bitrate = 20000;
    StreamConfig.packetSize = 1392;
    StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
    for (int mode = 0; mode < 3; ++mode) {
        VideoCcfbSupported = ccfbOffered(mode ? "a=" CCFB_HOST_ATTRIBUTE ":1\r\n" : "");
        EncryptionFeaturesSupported = mode == 2 ? 0 : SS_ENC_CONTROL_V2;
        EncryptionFeaturesEnabled = 0;
        int length;
        char* sdp = getSdpPayloadForStreamConfig(14, &length);
        REQUIRE(sdp && length > 0);
        bool echoed = strstr(sdp, "a=" CCFB_CLIENT_ATTRIBUTE ":1") != NULL;
        free(sdp);
        REQUIRE(echoed == (mode == 1) && VideoCcfbSupported == echoed);
    }
    return true;
}

int main(void) {
    if (initializePlatform() != 0) return 1;
    bool ok = checkSocket(AF_INET) && checkSocket(AF_INET6) && checkNegotiation();
    cleanupPlatform();
    return ok ? 0 : 1;
}
