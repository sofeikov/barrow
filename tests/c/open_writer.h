/* A writer as a result, which suits the tests, or NULL after an error. */
static brw_writer *open_writer(const char *path, const struct ArrowSchema *schema, const brw_write_opts *opts)
{
    brw_writer *w = (brw_writer *)&w;       /* any pointer that is wrong */
    int bad = brw_writer_open(&w, path, schema, opts);
    if ((bad != 0) != (w == NULL)) abort();
    return w;
}
