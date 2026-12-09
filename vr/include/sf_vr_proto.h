#ifndef SF_VR_PROTO_H
#define SF_VR_PROTO_H

#include <stdint.h>

#define SF_VR_PROTO_MAGIC   0x52564653u /* "SFVR" */
#define SF_VR_PROTO_VERSION 1u
#define SF_VR_DEFAULT_SOCK  "/tmp/sf-vr-cdsp.sock"

enum SfVrOp {
    SF_VR_OP_HELLO     = 1u,
    SF_VR_OP_RUN_STRIP = 2u,
    SF_VR_OP_IDLE      = 3u,
    SF_VR_OP_PING      = 4u,
};

enum SfVrStatus {
    SF_VR_STATUS_OK      = 0u,
    SF_VR_STATUS_BUSY    = 1u,
    SF_VR_STATUS_BAD_REQ = 2u,
    SF_VR_STATUS_ERROR   = 3u,
};

/* 32-byte fixed little-endian request from OpenXR layer to sf_vr_cdspd */
typedef struct SfVrReq {
    uint32_t magic;
    uint32_t op;
    uint32_t mw;      /* macro-width  (input_w / 4, output_w / 8) */
    uint32_t mh_in;   /* input macro-rows staged at d_in */
    uint32_t y_keep0; /* first macro-row of mh_in to keep in output */
    uint32_t mh_out;  /* output macro-rows written at d_out */
    uint32_t d_in;    /* 64 KiB-aligned offset in shared udmabuf */
    uint32_t d_out;   /* 64 KiB-aligned offset in shared udmabuf */
} SfVrReq;

/* 32-byte fixed little-endian response (+ optional SCM_RIGHTS fd on HELLO) */
typedef struct SfVrResp {
    uint32_t magic;
    uint32_t status;
    uint32_t u0; /* HELLO: proto version | RUN_STRIP: dsp_usec | PING: jobs_ok */
    uint32_t u1; /* HELLO: dmabuf_bytes  | RUN_STRIP: bands    | PING: jobs_busy */
    uint32_t io_base;
    uint32_t io_bytes;
    uint32_t wgt_offset;
    uint32_t flags;
} SfVrResp;

#endif /* SF_VR_PROTO_H */
