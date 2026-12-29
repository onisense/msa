/*
 * ps3recomp - run a draw-engine backend on a thread of its own (MotorStorm port)
 *
 * The FIFO walker used to do everything a draw costs: parse, decode vertices,
 * record host API commands. rsx_async_wrap() puts a proxy between the engine
 * and a real rsx_draw_backend:
 *   - the walker only records what each call asks for into a command ring;
 *   - geometry (index expansion, vertex decode) runs on a few worker threads;
 *   - one backend thread replays the ring, strictly in order, into the real
 *     backend, so that backend stays single-threaded and unchanged.
 *
 * Calls that return a handle the engine needs at once hand out a proxy handle
 * and create the real object later, in order. Calls that return data (or can
 * fail in a way the engine acts on) wait for the ring to drain.
 *
 * Guest memory: workers read vertex and index data after the walker has moved
 * on, so everything that tells the guest "the RSX is past this point" (label,
 * reference, report, GET, flip) must call geom_fence first.
 */
#ifndef PS3RECOMP_RSX_ASYNC_BACKEND_H
#define PS3RECOMP_RSX_ASYNC_BACKEND_H

#include "rsx_draw_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rsx_geom_batch { u32 first, count; } rsx_geom_batch;

/* One draw's geometry: inputs copied out of the register file by the walker,
 * outputs filled by rsx_geom_job_run on whichever thread takes the job. The
 * buffers belong to the slot and are reused. */
struct rsx_geom_job {
    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan  plan;
    u32 primitive;
    int rebuild;                    /* becomes an (indexed) triangle list */
    rsx_geom_batch* arr; u32 n_arr;
    rsx_geom_batch* idx; u32 n_idx;
    rsx_geom_batch batches[2][256];
    u32 base_index;
    rsx_dsp_index_array ia;
    int restart_en; u32 restart_val;
    u8* inl; u32 inl_bytes, inl_cap;
    int prebuilt;                   /* verts/uploaded already filled in */
    int queued;                     /* its user gives `memo` back (rsx_geom_memo_drop) */
    void* memo;                     /* verts and indices belong to this: geometry kept from before */

    int ok;
    u8*  verts;   u64 verts_cap;
    u32  uploaded;                  /* vertices to upload */
    u32* indices; u32 index_cap;
    u32  n_index;                   /* 0 = not indexed */
};

/* Implemented by the engine (rsx_draw_engine.c). Thread-safe. */
void rsx_geom_job_run(struct rsx_geom_job* job);
void rsx_geom_memo_drop(void* memo);
u32* rsx_geom_memo_home(void* memo);        /* for draw_home; only the thread that draws touches it */
/* Room for a job's vertices and indices, given back once drawn. Thread-safe. */
void* rsx_geom_room_get(u64 bytes, u64* cap);
void  rsx_geom_room_put(void** p, u64* cap);

/* The proxy over `real`, or `real` itself when RSX_ASYNC=0 or threads cannot
 * be started. RSX_GEOM_THREADS=<n> sets the worker count (default 2). */
const rsx_draw_backend* rsx_async_wrap(const rsx_draw_backend* real);
int  rsx_async_active(void);
/* Wait for everything queued. Only from the thread that feeds the engine (one producer). */
void rsx_async_flush(void);

#ifdef __cplusplus
}
#endif
#endif
