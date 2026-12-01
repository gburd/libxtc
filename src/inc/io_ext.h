/* DO NOT EDIT: automatically built by dist/s_include. */

#ifndef IO_EXT_H
#define IO_EXT_H

const char *xtc_io_backend_name __P((void));
const char *xtc_tls_get_cipher __P((const xtc_tls_t *));
const char *xtc_tls_get_version __P((const xtc_tls_t *));
int  __xtc_tls_fd_bind __P((int, xtc_tls_t *));
int  xtc_tls_create  __P((xtc_tls_ctx_t *, int, xtc_tls_t **));
int  xtc_tls_create_transport __P((xtc_tls_ctx_t *, const xtc_tls_transport_t *, xtc_tls_t **));
int  xtc_tls_ctx_create __P((xtc_tls_role_t, const xtc_tls_opts_t *, xtc_tls_ctx_t **));
int  xtc_tls_ctx_set_sni_cb __P((xtc_tls_ctx_t *, xtc_tls_sni_fn, void *));
int  xtc_tls_enable_ktls __P((xtc_tls_t *));
int  xtc_tls_get_alpn_selected __P((const xtc_tls_t *, const unsigned char **, unsigned int *));
int  xtc_tls_get_cipher_bits __P((const xtc_tls_t *));
int  xtc_tls_get_peer_common_name __P((const xtc_tls_t *, char *, size_t));
int  xtc_tls_get_peer_issuer_dn __P((const xtc_tls_t *, char *, size_t));
int  xtc_tls_get_peer_serial __P((const xtc_tls_t *, char *, size_t));
int  xtc_tls_get_peer_subject_dn __P((const xtc_tls_t *, char *, size_t));
int  xtc_tls_get_server_cert_hash __P((const xtc_tls_t *, unsigned char *, size_t, size_t *));
int  xtc_tls_get_verify_error __P((const xtc_tls_t *, long *, char *, size_t));
int  xtc_tls_handshake __P((xtc_tls_t *));
int  xtc_tls_has_peer_cert __P((const xtc_tls_t *));
int  xtc_tls_ktls_active __P((const xtc_tls_t *));
int  xtc_tls_read  __P((xtc_tls_t *, void *, size_t, size_t *));
int  xtc_tls_sendfile __P((xtc_tls_t *, int, int64_t, size_t, size_t *));
int  xtc_tls_set_hostname __P((xtc_tls_t *, const char *));
int  xtc_tls_shutdown __P((xtc_tls_t *));
int  xtc_tls_wants_read  __P((const xtc_tls_t *));
int  xtc_tls_wants_write __P((const xtc_tls_t *));
int  xtc_tls_write __P((xtc_tls_t *, const void *, size_t, size_t *));
int __xtc_io_aio_submit_ns __P((xtc_io_t *, xtc_aio_t *));
int __xtc_io_backend_init __P((xtc_io_t *));
int __xtc_io_register_wakeup __P((xtc_io_t *, int));
int __xtc_io_sim_defer_cb __P((xtc_io_t *, int64_t, void (*)(void *), void (*)(void *), void *));
int __xtc_net_close_charged __P((int));
int __xtc_net_frame_marked __P((const uint8_t *, size_t *));
int __xtc_net_recv_frame_fd __P((int, void **, size_t *, size_t, int64_t, int *));
int __xtc_net_recv_frame_mark __P((int, void **, size_t *, size_t, int64_t, int *));
int __xtc_net_send_frame_fd __P((int, const void *, size_t, int));
int __xtc_net_send_frame_marked __P((int, const void *, size_t));
int __xtc_tls_fd __P((const xtc_tls_t *));
int xtc_bdev_flush __P((xtc_bdev_t *));
int xtc_bdev_open __P((const char *, int, xtc_bdev_t **));
int xtc_io_aio_submit __P((xtc_io_t *, xtc_aio_t *));
int xtc_io_create __P((xtc_io_t **));
int xtc_io_del_fd __P((xtc_io_t *, int));
int xtc_io_mod_fd __P((xtc_io_t *, int, uint32_t, void *));
int xtc_io_poll __P((xtc_io_t *, xtc_io_event_t *, int, int64_t, int *));
int xtc_io_reg_fd __P((xtc_io_t *, int, uint32_t, void *));
int xtc_io_wakeup __P((xtc_io_t *));
int xtc_net_accept __P((int, int *));
int xtc_net_apply_tcp_opts_ex __P((int, const xtc_tcp_opts_t *, uint32_t *));
int xtc_net_dial_deadline __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int64_t, int *));
int xtc_net_listen_backlog __P((xtc_net_family_t, const char *, int, const xtc_tcp_opts_t *, int, int *));
int xtc_net_recv_frame __P((int, void **, size_t *, size_t, int64_t));
int xtc_net_send_frame __P((int, const void *, size_t));
int xtc_net_send_framev __P((int, const struct iovec *, int));
int xtc_tls_handshake_deadline __P((xtc_tls_t *, int64_t));
int64_t __xtc_io_sim_next_due __P((xtc_io_t *));
ssize_t xtc_bdev_pread __P((xtc_bdev_t *, void *, size_t, uint64_t));
ssize_t xtc_bdev_pwrite __P((xtc_bdev_t *, const void *, size_t, uint64_t));
uint32_t xtc_bdev_logical_sector __P((const xtc_bdev_t *));
uint32_t xtc_bdev_physical_sector __P((const xtc_bdev_t *));
uint64_t xtc_bdev_capacity __P((const xtc_bdev_t *));
void __xtc_io_backend_fini __P((xtc_io_t *));
void __xtc_io_sim_aio_release __P((xtc_io_t *, const xtc_aio_t *));
void __xtc_net_ktls_seen __P((void));
void __xtc_tls_fd_unbind __P((int, const xtc_tls_t *));
void xtc_bdev_close __P((xtc_bdev_t *));
void xtc_io_destroy __P((xtc_io_t *));
void xtc_runtime_get_iowq_workers __P((unsigned *, unsigned *));
void xtc_runtime_set_iowq_workers __P((unsigned, unsigned));
void xtc_tls_ctx_destroy __P((xtc_tls_ctx_t *));
void xtc_tls_destroy __P((xtc_tls_t *));
xtc_tls_t *xtc_tls_by_fd __P((int));

#endif /* IO_EXT_H */
