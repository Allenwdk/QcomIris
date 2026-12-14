#!/usr/bin/env python3
"""Run the actual Iris completion and requeue code against an HFI queue model."""
from pathlib import Path
import os
import subprocess
import tempfile


MODEL = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#define MAX_OUTPUT_BUFS 24U
#define TRUE 1
#define FALSE 0
#define HFI_BUF_FW_FLAG_LAST 1
#define HFI_BUF_FW_FLAG_PSC_LAST 2
#define IO_NO_INCREMENT 0
#define QcomIrisStreaming 3
typedef struct {void *va; uint32_t iova, bytes, external_gpu, mapped;} IRIS_DMA_BUF;
struct qcom_iris_session {unsigned state, encoder;};
struct qcom_iris_frame {unsigned index, hfi_flags, data_size;};
typedef struct {
    struct qcom_iris_session sess;
    unsigned closing,failed_flag,drc_pending,out_started,is_encoder,out_buf_count;
    unsigned out_buf_in_hw[MAX_OUTPUT_BUFS],out_buf_held_by_gpu[MAX_OUTPUT_BUFS];
    IRIS_DMA_BUF out_bufs[MAX_OUTPUT_BUFS];
    uint32_t out_buf_retry_mask;
    unsigned ev_frame,frames_encoded,frames_decoded,zero_out_seq,drc_last_seen,drain_last_seen;
} IRIS_USER_SESSION;
static unsigned failures,queued,invalidated,fifoFull,attempts;
static int qcom_iris_session_queue_output(struct qcom_iris_session *s,unsigned index,
                                           uint32_t va,uint32_t bytes) {
    assert(s->state==QcomIrisStreaming && va==4096*(index+1) && bytes==4096);
    attempts++;
    if(failures) { failures--; return -11; }
    ++queued;
    return 0;
}
static void invalidate_to_poc(void *p,uint32_t bytes) {
    assert(p && bytes==4096);
    invalidated++;
}
static IRIS_USER_SESSION *us_from_sess(struct qcom_iris_session *s) {
    return (IRIS_USER_SESSION *)s;
}
static int us_fifo_push(IRIS_USER_SESSION *us,const struct qcom_iris_frame *f) {
    assert(us && f);
    return !fifoFull;
}
static void KeSetEvent(unsigned *p,int boost,int wait) {
    assert(!boost && !wait);
    (*p)++;
}
"""

CASES = r"""
int main(void) {
    IRIS_USER_SESSION u={.sess.state=QcomIrisStreaming,.out_started=1,.out_buf_count=24};
    const unsigned k=23;
    u.out_bufs[k]=(IRIS_DMA_BUF){NULL,4096*(k+1),4096,1,1};
    struct qcom_iris_frame f={.index=k};
    failures=2;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(attempts==2 && !queued && u.out_buf_retry_mask==(1u<<k));
    assert(!invalidated && u.ev_frame==1 && u.zero_out_seq==1);
    u.drc_pending=1;
    us_retry_pending_outputs(&u);
    assert(attempts==2 && u.out_buf_retry_mask==(1u<<k));
    u.drc_pending=0;
    us_retry_pending_outputs(&u);
    assert(queued==1 && u.out_buf_in_hw[k] && !u.out_buf_retry_mask);
    us_requeue_output(&u,k);
    assert(queued==1);
    u.out_buf_held_by_gpu[k]=1;
    u.out_buf_in_hw[k]=0;
    u.out_buf_retry_mask=1u<<k;
    us_retry_pending_outputs(&u);
    assert(!u.out_buf_retry_mask && queued==1);
    u.out_buf_held_by_gpu[k]=0;
    f.data_size=16;
    fifoFull=1;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(queued==2 && !invalidated && !u.frames_decoded);
    fifoFull=0;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(queued==2 && u.frames_decoded==1);
    f.data_size=0;
    f.hfi_flags=HFI_BUF_FW_FLAG_LAST|HFI_BUF_FW_FLAG_PSC_LAST;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(queued==2 && u.drain_last_seen && u.drc_last_seen && u.zero_out_seq==1);
    f.hfi_flags=0;
    u.out_bufs[k].va=&u;
    u.out_bufs[k].external_gpu=0;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(queued==3 && invalidated==1);
    u.sess.encoder=u.is_encoder=1;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(queued==4 && invalidated==1);
    u.closing=1;
    sess_out_done_cb(NULL,&u.sess,&f);
    assert(queued==4 && u.ev_frame==7);
    u.closing=0;
    u.failed_flag=1;
    us_requeue_output(&u,k);
    u.failed_flag=0;
    us_requeue_output(&u,UINT32_MAX);
    u.out_bufs[k].mapped=0;
    us_requeue_output(&u,k);
    assert(queued==4 && invalidated==1);
    puts("PASS: Iris retry, GPU ownership, DRC/EOS, FIFO overflow, closing and DMA attributes");
}
"""


def main() -> None:
    source = (Path(__file__).resolve().parents[1] / "kmd/QcomIris.c").read_text()
    start = source.index('_Static_assert(MAX_OUTPUT_BUFS')
    end = source.index('static void sess_sc_cb(', start)
    with tempfile.TemporaryDirectory() as name:
        binary = Path(name) / "iris_output"
        subprocess.run([os.environ.get("CC", "clang"), "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-x", "c", "-", "-o", binary],
                       input=MODEL + source[start:end] + CASES, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
