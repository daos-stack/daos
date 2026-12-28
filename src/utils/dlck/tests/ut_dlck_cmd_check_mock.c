#include "ut_dlck_cmd_check_mock.h"

struct iter_fetch_result iter_fetch_result;

int
__wrap_dlck_engine_init(struct dlck_args_engine *args, struct dlck_engine **engine_ptr)
{
	int rc;

	check_expected_ptr(args);
	assert_non_null(engine_ptr);
	rc = mock_type(int);
	if (rc == DER_SUCCESS)
		*engine_ptr = mock_ptr_type(struct dlck_engine *);
	return rc;
}

int
__wrap_dlck_engine_start(struct dlck_engine *engine)
{
	check_expected_ptr(engine);
	return mock_type(int);
}

int
__wrap_dlck_engine_stop(struct dlck_engine *engine)
{
	check_expected_ptr(engine);
	return mock_type(int);
}

int
__wrap_dlck_engine_fini(struct dlck_engine *engine)
{
	check_expected_ptr(engine);
	return mock_type(int);
}

int
__wrap_dlck_pool_list(d_list_t *file_list)
{
	check_expected_ptr(file_list);
	return mock_type(int);
}

int
__wrap_dlck_pool_mkdir_all(const char *storage_path, d_list_t *files, struct checker *ck)
{
	check_expected_ptr(storage_path);
	check_expected_ptr(files);
	check_expected_ptr(ck);
	return mock_type(int);
}

int
__wrap_dlck_engine_exec_all(struct dlck_engine *engine, arg_alloc_fn_t arg_alloc_fn,
			    void *arg_alloc_fn_arg, arg_free_fn_t arg_free_fn,
			    void *arg_free_fn_arg, dlck_ult_func worker, struct checker *ck)
{
	check_expected_ptr(engine);
	assert_ptr_equal(arg_alloc_fn, dlck_xstream_arg_alloc);
	check_expected_ptr(arg_alloc_fn_arg);
	assert_ptr_equal(arg_free_fn, dlck_xstream_arg_free);
	check_expected_ptr(arg_free_fn_arg);
	check_expected_ptr(worker);
	check_expected_ptr(ck);
	return mock_type(int);
}

void
__wrap_dlck_report_results(struct checker_status *sts, unsigned targets, struct checker *ck)
{
	check_expected_ptr(sts);
	check_expected(targets);
	check_expected_ptr(ck);
}

char *
__wrap_mkdtemp(char *template)
{
	char *result;

	check_expected_ptr(template);
	result = mock_ptr_type(char *);
	if (result == NULL)
		errno = mock_type(int);
	return result;
}

int
__wrap_dlck_xstream_arg_alloc(struct dlck_engine *engine, int idx, void *ctrl_ptr,
			      void **output_arg)
{
	int rc;

	check_expected_ptr(engine);
	check_expected(idx);
	check_expected_ptr(ctrl_ptr);
	assert_non_null(output_arg);
	rc = mock_type(int);
	if (rc == DER_SUCCESS)
		*output_arg = mock_ptr_type(void *);
	return rc;
}

void
__wrap_dlck_xstream_arg_free(void *ctrl_ptr, void **arg)
{
	check_expected_ptr(ctrl_ptr);
	assert_non_null(arg);
	check_expected_ptr(*arg);
	*arg = NULL;
}

int
__wrap_dlck_checker_worker_init(struct checker_options *options, const char *log_dir,
				uuid_t po_uuid, int tgt_id, struct checker *main_ck,
				struct checker *ck)
{
	int rc;

	check_expected_ptr(options);
	check_expected_ptr(log_dir);
	check_expected_ptr(po_uuid);
	check_expected(tgt_id);
	check_expected_ptr(main_ck);
	assert_non_null(ck);
	rc = mock_type(int);
	if (rc == DER_SUCCESS)
		*ck = *mock_ptr_type(struct checker *);
	return rc;
}

void
__wrap_dlck_checker_worker_fini(struct checker *ck)
{
	check_expected_ptr(ck);
}

int
__wrap_dlck_pool_file_preallocate(const char *storage_path, uuid_t po_uuid, int tgt_id)
{
	check_expected_ptr(storage_path);
	check_expected_ptr(po_uuid);
	check_expected(tgt_id);
	return mock_type(int);
}

int
__wrap_ds_mgmt_file(const char *dir, const uuid_t pool_uuid, const char *fname, int *idx,
		    char **fpath)
{
	int rc;

	check_expected_ptr(dir);
	check_expected_ptr(pool_uuid);
	check_expected(fname);
	check_expected_ptr(idx);
	assert_non_null(fpath);
	rc = mock_type(int);
	if (rc == DER_SUCCESS)
		*fpath = mock_ptr_type(char *);
	return rc;
}

int
__wrap_ilog_root_is_valid(struct ilog_df *ilog_df, struct checker *ck)
{
	check_expected_ptr(ilog_df);
	check_expected_ptr(ck);
	return mock_type(int);
}

int
__wrap_dbtree_check_inplace(struct btr_root *root, struct umem_attr *uma, void *priv,
			    enum vos_tree_class tree_class, struct checker *ck)
{
	check_expected_ptr(root);
	check_expected_ptr(uma);
	check_expected_ptr(priv);
	check_expected(tree_class);
	check_expected_ptr(ck);
	return mock_type(int);
}

void
mock_indent_set(struct checker *ck)
{
	check_expected_ptr(ck);
	check_expected(ck->ck_level);
}

int
__wrap_vos_pool_open_metrics(const char *path, uuid_t uuid, unsigned int flags, void *metrics,
			     struct checker *ck, daos_handle_t *poh)
{
	int rc;

	check_expected(path);
	check_expected_ptr(uuid);
	check_expected(flags);
	check_expected_ptr(metrics);
	check_expected_ptr(ck);
	assert_non_null(poh);
	rc = mock_type(int);
	if (ck != NULL)
		ck->ck_status.rc = rc;
	if (rc == DER_SUCCESS)
		poh->cookie = mock_type(uint64_t);
	return rc;
}

int
__wrap_vos_pool_close(daos_handle_t poh)
{
	check_expected(poh.cookie);
	return mock_type(int);
}

int
__wrap_vos_cont_open_ex(daos_handle_t poh, uuid_t co_uuid, struct checker *ck, daos_handle_t *coh)
{
	int rc;

	check_expected(poh.cookie);
	check_expected_ptr(co_uuid);
	check_expected_ptr(ck);
	assert_non_null(coh);
	rc = mock_type(int);
	if (ck != NULL)
		ck->ck_status.rc = rc;
	if (rc == DER_SUCCESS)
		coh->cookie = mock_type(uint64_t);
	return rc;
}

int
__wrap_vos_cont_close(daos_handle_t coh)
{
	check_expected(coh.cookie);
	return mock_type(int);
}

int
__wrap_dbtree_iter_prepare(daos_handle_t toh, unsigned int options, daos_handle_t *ih)
{
	int rc;

	check_expected(toh.cookie);
	check_expected(options);
	assert_non_null(ih);
	rc = mock_type(int);
	if (rc == DER_SUCCESS)
		ih->cookie = mock_type(uint64_t);
	return rc;
}

int
__wrap_dbtree_open_inplace(struct btr_root *root, struct umem_attr *uma, daos_handle_t *toh)
{
	int rc;

	check_expected_ptr(root);
	check_expected_ptr(uma);
	assert_non_null(toh);
	rc = mock_type(int);
	if (rc == DER_SUCCESS)
		toh->cookie = mock_type(uint64_t);
	return rc;
}

int
__wrap_dbtree_close(daos_handle_t toh)
{
	check_expected(toh.cookie);
	return mock_type(int);
}

int
__wrap_dbtree_iter_probe(daos_handle_t ih, dbtree_probe_opc_t opc, uint32_t intent, d_iov_t *key,
			 daos_anchor_t *anchor)
{
	check_expected(ih.cookie);
	check_expected(opc);
	check_expected(intent);
	check_expected_ptr(key);
	check_expected_ptr(anchor);
	return mock_type(int);
}

int
__wrap_dbtree_iter_finish(daos_handle_t ih)
{
	check_expected(ih.cookie);
	return mock_type(int);
}

int
__wrap_dbtree_iter_fetch(daos_handle_t ih, d_iov_t *key, d_iov_t *value, daos_anchor_t *anchor)
{
	int rc;

	check_expected(ih.cookie);
	check_expected_ptr(key);
	check_expected_ptr(value);
	check_expected_ptr(anchor);
	rc = mock_type(int);
	if (rc == DER_SUCCESS && iter_fetch_result.buffer != NULL) {
		d_iov_set(value, iter_fetch_result.buffer, iter_fetch_result.length);
		iter_fetch_result.buffer = NULL;
		iter_fetch_result.length = 0;
	}
	return rc;
}

int
__wrap_dbtree_iter_next(daos_handle_t ih)
{
	check_expected(ih.cookie);
	return mock_type(int);
}

int
command_setup(void **state)
{
	static struct command_fixture ctx;

	iter_fetch_result = (struct iter_fetch_result){0};
	memset(&ctx, 0, sizeof(ctx));
	strcpy(ctx.template, "/tmp/dlck_check_XXXXXX");
	ctx.ctrl.common.log_dir      = "/tmp";
	ctx.ctrl.engine.storage_path = "/storage";
	ctx.ctrl.engine.targets      = 2;
	ctx.ctrl.checker.ck_prefix   = "";
	ctx.ctrl.checker.ck_vprintf  = mock_ck_vprintf;
	D_INIT_LIST_HEAD(&ctx.ctrl.files.list);
	*state = &ctx;
	return 0;
}
