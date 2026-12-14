// SPDX-License-Identifier: AGPL-3.0-or-later
// Decode one 128x128 keyframe on Iris and compare every NV12 byte with FFmpeg.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win_iris_ioctl.h"

enum { SIDE = 128, NV12_SIZE = SIDE * SIDE * 3 / 2, INPUT_LIMIT = 128 * 1024 };

struct Input {
    WIN_IRIS_DECODE_REQ request;
    uint8_t data[INPUT_LIMIT];
};
struct Output {
    WIN_IRIS_DECODE_RESP response;
    uint8_t data[NV12_SIZE];
};

static DWORD read_input(const char *path, uint8_t *data, DWORD capacity)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        return 0;
    }
    size_t n = fread(data, 1, capacity, file);
    int valid = n && fgetc(file) == EOF && !ferror(file);
    if (fclose(file) || !valid) {
        fprintf(stderr, "Invalid or oversized input %s\n", path);
        return 0;
    }
    return (DWORD)n;
}

static int check_frame(HANDLE device, uint32_t codec, const char *sample, const char *reference)
{
    struct Input input = {0};
    struct Output output = {0};
    uint8_t expected[NV12_SIZE];
    DWORD bytes = read_input(sample, input.data, sizeof(input.data));
    if (!bytes || read_input(reference, expected, sizeof(expected)) != sizeof(expected)) return 1;

    WIN_IRIS_OPEN_REQ open = {codec, SIDE, SIDE, 0};
    WIN_IRIS_OPEN_RESP session = {0};
    DWORD returned = 0;
    if (!DeviceIoControl(device, IOCTL_IRIS_OPEN_SESSION, &open, sizeof(open), &session,
                         sizeof(session), &returned, NULL) || returned != sizeof(session) ||
        session.status || !session.session_handle) {
        fprintf(stderr, "%s open failed, status=%d error=%lu\n", sample, session.status, GetLastError());
        return 1;
    }
    input.request.session_handle = session.session_handle;
    input.request.flags = IRIS_DECODE_FLAG_DRAIN;
    input.request.timestamp_us = 33333;
    input.request.in_bytes = bytes;
    BOOL ok = DeviceIoControl(device, IOCTL_IRIS_DECODE_FRAME, &input, sizeof(input.request) + bytes,
                              &output, sizeof(output), &returned, NULL);
    const WIN_IRIS_DECODE_RESP *frame = &output.response;
    int failed = !ok || returned != sizeof(output) || frame->status || frame->frames_decoded != 1 ||
                 frame->out_bytes != NV12_SIZE || frame->crop_width != SIDE || frame->crop_height != SIDE ||
                 frame->out_width != SIDE || frame->out_height != SIDE || frame->bit_depth != 8 ||
                 !frame->irq_count || memcmp(output.data, expected, sizeof(expected));
    printf("%s ok=%d status=%d frames=%u bytes=%u stride=%ux%u crop=%ux%u depth=%u irq=%u match=%d\n",
           sample, ok, frame->status, frame->frames_decoded, frame->out_bytes, frame->out_width,
           frame->out_height, frame->crop_width, frame->crop_height, frame->bit_depth,
           frame->irq_count, !failed);
    WIN_IRIS_CLOSE_REQ close = {session.session_handle, 0};
    if (!DeviceIoControl(device, IOCTL_IRIS_CLOSE_SESSION, &close, sizeof(close), NULL, 0, &returned, NULL)) {
        fprintf(stderr, "%s close failed, error=%lu\n", sample, GetLastError());
        return 1;
    }
    return failed;
}

int main(void)
{
    HANDLE device = CreateFileW(QCOM_IRIS_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Iris open failed, error=%lu\n", GetLastError());
        return 8;
    }
    int mask = check_frame(device, WIN_IRIS_CODEC_H264, "frame.h264", "frame.h264.nv12");
    mask |= check_frame(device, WIN_IRIS_CODEC_HEVC, "frame.hevc", "frame.hevc.nv12") << 1;
    mask |= check_frame(device, WIN_IRIS_CODEC_VP9, "frame.vp9", "frame.vp9.nv12") << 2;
    if (!CloseHandle(device)) mask |= 8;
    printf("IRIS_READBACK=%s\n", mask ? "FAIL" : "PASS");
    return mask;
}
