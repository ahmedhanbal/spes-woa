/* Escape channel over D3DKMT for drivers without a D3D runtime (fd_wddm_kmt.c). */
#ifndef FD_WDDM_KMT_H
#define FD_WDDM_KMT_H
#ifdef __cplusplus
extern "C" {
#endif
struct fd_wddm_kmt;
/* shim fd of a new D3DKMT device on the SpesGpu adapter, or -1 when there is none */
int fd_wddm_kmt_open(struct fd_wddm_kmt **out);
void fd_wddm_kmt_close(struct fd_wddm_kmt *kmt);
unsigned fd_wddm_reg_dword(const char *name, unsigned def);
void SpesWddmLogf(const char *fmt, ...);
#ifdef __cplusplus
}
#endif
#endif
