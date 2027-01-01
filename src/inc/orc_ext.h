/* DO NOT EDIT: automatically built by dist/s_include. */

#ifndef ORC_EXT_H
#define ORC_EXT_H

int       xtc_reg_del __P((xtc_reg_t *, const char *, xtc_pid_t));
int       xtc_reg_get __P((xtc_reg_t *, const char *, xtc_pid_t *));
int       xtc_reg_put __P((xtc_reg_t *, const char *, xtc_pid_t, void *, unsigned));
int       xtc_reg_register __P((xtc_reg_t *, const char *, xtc_pid_t));
int       xtc_reg_send_wait __P((xtc_reg_t *, const char *, const void *, size_t, int64_t));
int       xtc_reg_visit __P((xtc_reg_t *, const char *, xtc_reg_visit_fn, void *, int *));
int __xtc_orc_start_wait __P((xtc_notify_t *, void (*)(void *), void *));
int __xtc_osproc_fds_gone __P((const xtc_osproc_t *));
int __xtc_reg_key_count __P((xtc_reg_t *, const char *));
int __xtc_reg_set __P((xtc_reg_t *, const char *, xtc_pid_t));
int __xtc_sup_abandon_wait __P((xtc_supervisor_t *));
int __xtc_sup_start_ex __P((xtc_loop_t *, const xtc_sup_opts_t *, const xtc_child_spec_t *, int, void (*)(void *), void *, xtc_supervisor_t **));
int __xtc_sup_start_rc __P((const xtc_supervisor_t *));
int xtc_launch __P((xtc_loop_t *, xtc_launch_fn, void *, int64_t, const xtc_launch_opts_t *, intptr_t *));
int xtc_reg_whereis_wait __P((xtc_reg_t *, const char *, xtc_pid_t, int64_t, xtc_pid_t *));
int xtc_sup_add_child __P((xtc_supervisor_t *, const xtc_child_spec_t *, xtc_pid_t *));
int xtc_sup_child_restarts __P((const xtc_supervisor_t *, int, int *));
int xtc_sup_join __P((xtc_supervisor_t *, int64_t));
int xtc_sup_stop __P((xtc_supervisor_t *));
int xtc_svr_call __P((xtc_pid_t, const void *, size_t, void **, size_t *, int64_t));
int xtc_svr_call_abortable __P((xtc_pid_t, const void *, size_t, void **, size_t *, int64_t, xtc_abort_token_t *));
int xtc_svr_cast_dtor __P((xtc_pid_t, void *, size_t, xtc_msg_dtor_fn, void *));
int xtc_svr_continue __P((void *));
int xtc_tnt_run __P((const xtc_tnt_spec_t *));
uint8_t xtc_tnt_shard_id __P((void));
void *xtc_tnt_recv_take __P((xtc_tnt_message_t *));
void *xtc_tnt_scratch_arena __P((size_t));
void __xtc_app_forked __P((void));
void __xtc_reg_reaper_set __P((xtc_reg_t *, xtc_pid_t));
void __xtc_sup_keep_draining __P((xtc_supervisor_t *));
void __xtc_sup_loop_gone __P((xtc_supervisor_t *));
void __xtc_xproc_forked __P((void));
void xtc_sup_child_main __P((void *));
void xtc_svr_child_main __P((void *));
void xtc_tnt_register_timer __P((uint64_t, uint16_t));
void xtc_tnt_stop __P((void));
xtc_proc_fn __xtc_app_kid_fn __P((xtc_proc_fn, void *));
xtc_supervisor_t *xtc_app_supervisor __P((const xtc_app_t *));
xtc_svr_call_t *xtc_svr_call_save __P((const xtc_svr_call_t *));
xtc_tnt_handle_t xtc_tnt_self __P((void));
xtc_tnt_io_result_t xtc_tnt_io_send __P((int, const void *, size_t));
xtc_tnt_io_result_t xtc_tnt_io_send_owned __P((int, void *, size_t));
xtc_tnt_io_result_t xtc_tnt_submit_close __P((int));
xtc_tnt_io_result_t xtc_tnt_submit_recv __P((int));
xtc_tnt_send_result_t xtc_tnt_send __P((xtc_tnt_handle_t, uint16_t, const void *, size_t));
xtc_tnt_send_result_t xtc_tnt_send_from __P((xtc_tnt_handle_t, xtc_tnt_handle_t, uint16_t, const void *, size_t));
xtc_tnt_spawn_error_t xtc_tnt_spawn __P((uint8_t, const void *, size_t, xtc_tnt_handle_t *));
xtc_tnt_spawn_error_t xtc_tnt_spawn_on __P((uint8_t, uint8_t, const void *, size_t));

#endif /* ORC_EXT_H */
