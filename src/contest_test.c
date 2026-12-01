/* contest_test.c — contest gate (log-contest-test): exchange-definition
 * parse/serialize round trip, presets, exchange routing onto a QSO, the
 * v1 → v2 store migration, contest CRUD, serial/dup/scoping queries,
 * delete semantics and the contest fields' ADIF round trip. Headless.
 *
 * Part of log-for-linux. GPL-3.0-or-later.
 */
#include "adif.h"
#include "contest.h"
#include "log_store.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

static LogflQso *
mk_qso (const char *call, const char *band, const char *mode, gint64 ts)
{
  LogflQso *q = logfl_qso_new ();
  q->call = g_strdup (call);
  q->band = g_strdup (band);
  q->mode = g_strdup (mode);
  q->ts = ts;
  return q;
}

static LogflStore *
mem_store (void)
{
  GError *err = NULL;
  LogflStore *s = logfl_store_open (":memory:", &err);
  g_assert_no_error (err);
  g_assert_nonnull (s);
  return s;
}

static LogflContest *
mk_contest (LogflStore *s, const char *name, const char *adif_id,
            const char *exch_def)
{
  GError *err = NULL;
  LogflContest *c = logfl_contest_new ();
  c->name = g_strdup (name);
  c->adif_id = g_strdup (adif_id);
  c->exch_def = g_strdup (exch_def);
  g_assert_true (logfl_store_contest_add (s, c, &err));
  g_assert_no_error (err);
  g_assert_cmpint (c->id, >, 0);
  return c;
}

/* Adds a contest QSO in one go. */
static void
add_cqso (LogflStore *s, gint64 contest, const char *call, const char *band,
          const char *mode, gint64 ts, gint64 stx)
{
  GError *err = NULL;
  LogflQso *q = mk_qso (call, band, mode, ts);
  q->contest_ref = contest;
  q->stx = stx;
  g_assert_true (logfl_store_add (s, q, &err));
  g_assert_no_error (err);
  logfl_qso_free (q);
}

static guint
count_scoped (LogflStore *s, gint64 contest)
{
  GError *err = NULL;
  LogflStoreQuery f = { .contest = contest };
  GPtrArray *l = logfl_store_list (s, &f, &err);
  g_assert_no_error (err);
  guint n = l->len;
  g_ptr_array_unref (l);
  return n;
}

/* --- exchange definitions ----------------------------------------------- */

static const char *DEF_TWO_FIELDS =
  "[exchange]\ntx_serial=true\nfields=nr;okres;\n"
  "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n"
  "[field:okres]\nlabel=Okres\ntype=text\nrequired=false\n";

static void
test_exch_def_roundtrip (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (DEF_TWO_FIELDS, &err);
  g_assert_no_error (err);
  g_assert_nonnull (def);
  g_assert_true (def->tx_serial);
  g_assert_cmpuint (def->fields->len, ==, 2);

  LogflExchField *f = def->fields->pdata[0];
  g_assert_cmpstr (f->key, ==, "nr");
  g_assert_cmpstr (f->label, ==, "Nr");
  g_assert_cmpint (f->type, ==, LOGFL_EXCH_SERIAL);
  g_assert_cmpstr (f->adif_num, ==, "SRX");
  g_assert_cmpstr (f->adif_text, ==, "SRX_STRING");
  g_assert_true (f->required);
  f = def->fields->pdata[1];
  g_assert_cmpstr (f->key, ==, "okres");
  g_assert_cmpint (f->type, ==, LOGFL_EXCH_TEXT);
  g_assert_false (f->required);

  /* Serialize → parse → identical shape (incl. the validity rule). */
  def->counts = LOGFL_COUNTS_EU_DX;
  def->zero_own_country = TRUE;
  char *text = logfl_exch_def_serialize (def);
  LogflExchDef *back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  g_assert_true (back->tx_serial);
  g_assert_cmpint (back->counts, ==, LOGFL_COUNTS_EU_DX);
  g_assert_true (back->zero_own_country);
  g_assert_cmpuint (back->fields->len, ==, 2);
  for (guint i = 0; i < 2; i++)
    {
      LogflExchField *a = def->fields->pdata[i];
      LogflExchField *b = back->fields->pdata[i];
      g_assert_cmpstr (a->key, ==, b->key);
      g_assert_cmpstr (a->label, ==, b->label);
      g_assert_cmpint (a->type, ==, b->type);
      g_assert_cmpstr (a->adif_num, ==, b->adif_num);
      g_assert_cmpstr (a->adif_text, ==, b->adif_text);
      g_assert_cmpint (a->required, ==, b->required);
    }
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (def);
}

static void
test_exch_def_errors (void)
{
  GError *err = NULL;

  /* No [exchange] group. */
  g_assert_null (logfl_exch_def_parse ("", &err));
  g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
  g_clear_error (&err);

  /* Unknown field type. */
  g_assert_null (logfl_exch_def_parse (
      "[exchange]\nfields=a;\n[field:a]\ntype=weird\n", &err));
  g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
  g_clear_error (&err);

  /* Bad ADIF target name. */
  g_assert_null (logfl_exch_def_parse (
      "[exchange]\nfields=a;\n[field:a]\nadif_num=b@d\n", &err));
  g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
  g_clear_error (&err);

  /* Not a keyfile at all — GKeyFile's own error is fine, just no crash. */
  g_assert_null (logfl_exch_def_parse ("\1\2 garbage", &err));
  g_assert_nonnull (err);
  g_clear_error (&err);

  /* An unknown counts rule must fail loud, not degrade to "all". */
  g_assert_null (logfl_exch_def_parse (
      "[exchange]\nfields=a;\ncounts=marsonly\n[field:a]\n", &err));
  g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
  g_clear_error (&err);
}

/* --- QSO validity under the contest rule -------------------------------- */

static LogflCtyInfo
cty_of (const char *country, const char *prefix, const char *cont)
{
  LogflCtyInfo i = { 0 };
  i.country = country;
  i.prefix = prefix;
  i.continent[0] = cont[0];
  i.continent[1] = cont[1];
  return i;
}

static const LogflContestPreset *
preset_named (const char *name)
{
  guint n = 0;
  const LogflContestPreset *p = logfl_contest_presets (&n);
  for (guint i = 0; i < n; i++)
    if (g_str_equal (p[i].name, name))
      return &p[i];
  g_assert_not_reached ();
}

static void
test_qso_validity (void)
{
  GError *err = NULL;
  LogflCtyInfo ok = cty_of ("Czech Republic", "OK", "EU");
  LogflCtyInfo oh = cty_of ("Finland", "OH", "EU");
  LogflCtyInfo k  = cty_of ("United States", "K", "NA");
  LogflCtyInfo py = cty_of ("Brazil", "PY", "SA");

  /* WAE: only QSOs crossing the EU boundary count. */
  LogflExchDef *wae =
      logfl_exch_def_parse (preset_named ("WAE DX")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (wae->counts, ==, LOGFL_COUNTS_EU_DX);
  g_assert_cmpint (logfl_contest_qso_validity (wae, &ok, &k), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (wae, &ok, &oh), ==,
                   LOGFL_QSO_NOT_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (wae, &k, &py), ==,
                   LOGFL_QSO_NOT_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (wae, &k, &ok), ==,
                   LOGFL_QSO_VALID);
  /* Unresolved side: benefit of the doubt. */
  g_assert_cmpint (logfl_contest_qso_validity (wae, &ok, NULL), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (wae, NULL, &oh), ==,
                   LOGFL_QSO_VALID);
  logfl_exch_def_free (wae);

  /* WAE RTTY: rules §12 lift the continental limit — everybody works
   * everybody, the own country included, and nothing scores zero. */
  LogflExchDef *waertty =
      logfl_exch_def_parse (preset_named ("WAE DX RTTY")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (waertty->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_false (waertty->zero_own_country);
  g_assert_cmpint (logfl_contest_qso_validity (waertty, &ok, &oh), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (waertty, &ok, &ok), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (waertty, &ok, &k), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (waertty, &k, &py), ==,
                   LOGFL_QSO_VALID);
  logfl_exch_def_free (waertty);

  /* EUHFC: Europeans only — judged from their side alone. */
  LogflExchDef *euhfc =
      logfl_exch_def_parse (preset_named ("EUHFC")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (euhfc->counts, ==, LOGFL_COUNTS_EU_ONLY);
  g_assert_cmpint (logfl_contest_qso_validity (euhfc, &ok, &oh), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (euhfc, &ok, &k), ==,
                   LOGFL_QSO_NOT_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (euhfc, NULL, &py), ==,
                   LOGFL_QSO_NOT_VALID);
  logfl_exch_def_free (euhfc);

  /* CQ WW: everyone counts, own country scores zero. */
  LogflExchDef *cqww =
      logfl_exch_def_parse (preset_named ("CQ WW")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_true (cqww->zero_own_country);
  LogflCtyInfo ol = cty_of ("Czech Republic", "OK", "EU");
  g_assert_cmpint (logfl_contest_qso_validity (cqww, &ok, &ol), ==,
                   LOGFL_QSO_ZERO_POINTS);
  g_assert_cmpint (logfl_contest_qso_validity (cqww, &ok, &oh), ==,
                   LOGFL_QSO_VALID);
  logfl_exch_def_free (cqww);

  /* SAC: only the Scandinavian entities of rules §2 count — Greenland is
   * one of them although it lies in NA, and Bear Island (a WAE-only entity
   * in cty.dat) is part of Svalbard. */
  LogflExchDef *sac =
      logfl_exch_def_parse (preset_named ("SAC")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (sac->counts, ==, LOGFL_COUNTS_ENTITIES);
  g_assert_cmpuint (g_strv_length (sac->counts_entities), ==, 11);
  g_assert_cmpstr (sac->counts_name, ==, "Scandinavian");
  LogflCtyInfo ox = cty_of ("Greenland", "OX", "NA");
  LogflCtyInfo aland = cty_of ("Aland Islands", "OH0", "EU");
  LogflCtyInfo bear = cty_of ("Bear Island", "JW/b", "EU");
  bear.waedc_only = TRUE;
  LogflCtyInfo dl = cty_of ("Fed. Rep. of Germany", "DL", "EU");
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, &oh), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, &ox), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, &aland), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, &bear), ==,
                   LOGFL_QSO_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, &dl), ==,
                   LOGFL_QSO_NOT_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, &k), ==,
                   LOGFL_QSO_NOT_VALID);
  g_assert_cmpint (logfl_contest_qso_validity (sac, &ok, NULL), ==,
                   LOGFL_QSO_VALID);
  logfl_exch_def_free (sac);

  /* Presets without a rule accept anything. */
  LogflExchDef *wpx =
      logfl_exch_def_parse (preset_named ("CQ WPX")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (wpx->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_cmpint (logfl_contest_qso_validity (wpx, &ok, &ol), ==,
                   LOGFL_QSO_VALID);
  logfl_exch_def_free (wpx);
}

/* Contests stored before validity rules existed pick theirs up from the
 * ADIF id; explicit defs (even counts=all) stay untouched. */
static void
test_backfill_validity (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  static const char *OLD_DEF =
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n";

  LogflContest *wae = logfl_contest_new ();
  wae->name = g_strdup ("WAE DX 2026");
  wae->adif_id = g_strdup ("DARC-WAEDC-CW");
  wae->exch_def = g_strdup (OLD_DEF);
  g_assert_true (logfl_store_contest_add (s, wae, &err));

  LogflContest *euhfc = logfl_contest_new ();
  euhfc->name = g_strdup ("EUHFC 2026");
  euhfc->adif_id = g_strdup ("EU-HF");
  euhfc->exch_def = g_strdup (OLD_DEF);
  g_assert_true (logfl_store_contest_add (s, euhfc, &err));

  /* Operator's own choice: explicit counts=all must survive. */
  LogflContest *own = logfl_contest_new ();
  own->name = g_strdup ("WAE for fun");
  own->adif_id = g_strdup ("DARC-WAEDC-SSB");
  own->exch_def = g_strdup (
      "[exchange]\ntx_serial=true\nfields=nr;\ncounts=all\n"
      "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n");
  g_assert_true (logfl_store_contest_add (s, own, &err));

  /* No ADIF id → nothing to infer from. */
  LogflContest *cust = logfl_contest_new ();
  cust->name = g_strdup ("Custom thing");
  cust->exch_def = g_strdup (OLD_DEF);
  g_assert_true (logfl_store_contest_add (s, cust, &err));

  /* Both parts of SAC share the rule — matched on the "SAC-" prefix. */
  LogflContest *sac = logfl_contest_new ();
  sac->name = g_strdup ("SAC SSB 2026");
  sac->adif_id = g_strdup ("SAC-SSB");
  sac->exch_def = g_strdup (OLD_DEF);
  g_assert_true (logfl_store_contest_add (s, sac, &err));

  /* All four preset-mapped contests get repaired: WAE, EUHFC and SAC gain
   * validity + scoring, the counts=all one keeps its validity edit but
   * still gains the scoring keys (independent knobs, LOG-3). */
  g_assert_cmpuint (logfl_contest_backfill_validity (s, &err), ==, 4);
  g_assert_no_error (err);

  LogflContest *back = logfl_store_contest_get (s, wae->id, &err);
  LogflExchDef *def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_EU_DX);
  g_assert_true (def->tx_serial);          /* the rest of the def survived */
  g_assert_cmpuint (def->fields->len, ==, 1);
  g_assert_nonnull (def->points);          /* LOG-3 scoring rode along */
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_COUNTRY_AREAS);
  g_assert_nonnull (def->mult_weight);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, euhfc->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_EU_ONLY);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_EXCH);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, own->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_nonnull (def->points);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, sac->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ENTITIES);
  g_assert_cmpuint (g_strv_length (def->counts_entities), ==, 11);
  g_assert_cmpstr (def->counts_name, ==, "Scandinavian");
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_CALL_AREAS);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  /* Second run: nothing left to do. */
  g_assert_cmpuint (logfl_contest_backfill_validity (s, &err), ==, 0);
  g_assert_no_error (err);

  logfl_contest_free (wae);
  logfl_contest_free (euhfc);
  logfl_contest_free (own);
  logfl_contest_free (cust);
  logfl_contest_free (sac);
  logfl_store_close (s);
}

/* WAE RTTY has no continental limit (rules §12): the backfill must never
 * hand a DARC-WAEDC-RTTY contest the eu-dx rule of the CW/SSB parts, which
 * it finds by the family's prefix. */
static void
test_backfill_waertty (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  static const char *OLD_DEF =
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n";
  const LogflContestPreset *p = preset_named ("WAE DX RTTY");

  /* Made from the preset: it names every key, so not a byte moves. */
  LogflContest *fresh =
      mk_contest (s, "WAE DX RTTY 2026", p->adif_id, p->exch_def);
  /* The id on a definition that names no rule at all: scoring and the
   * category lists come, the validity stays open. */
  LogflContest *bare =
      mk_contest (s, "WAE RTTY by hand", "DARC-WAEDC-RTTY", OLD_DEF);
  /* The CW part next to it still gets its limit. */
  LogflContest *cw = mk_contest (s, "WAE DX 2026", "DARC-WAEDC-CW", OLD_DEF);

  g_assert_cmpuint (logfl_contest_backfill_validity (s, &err), ==, 2);
  g_assert_no_error (err);

  LogflContest *back = logfl_store_contest_get (s, fresh->id, &err);
  g_assert_cmpstr (back->exch_def, ==, p->exch_def);
  LogflExchDef *def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, bare->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_nonnull (def->points);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_COUNTRY_AREAS);
  g_assert_nonnull (def->mult_weight);
  g_assert_cmpstr (def->cab[LOGFL_CAB_MODE][0], ==, "RTTY");
  g_assert_null (def->cab[LOGFL_CAB_MODE][1]);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, cw->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_EU_DX);
  g_assert_cmpstr (def->cab[LOGFL_CAB_MODE][0], ==, "CW");
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  /* Second run: nothing left to do. */
  g_assert_cmpuint (logfl_contest_backfill_validity (s, &err), ==, 0);
  g_assert_no_error (err);

  logfl_contest_free (fresh);
  logfl_contest_free (bare);
  logfl_contest_free (cw);
  logfl_store_close (s);
}

/* The 2026-09-20 finding: the category lists belong to the contest, and in
 * SAC to the seat. */
static void
test_cab_categories (void)
{
  GError *err = NULL;
  LogflCtyInfo ok = cty_of ("Czech Republic", "OK", "EU");
  LogflCtyInfo sm = cty_of ("Sweden", "SM", "EU");

  LogflExchDef *sac =
      logfl_exch_def_parse (preset_named ("SAC")->exch_def, &err);
  g_assert_no_error (err);

  /* Outside Scandinavia: all band or Low Band, nothing else; one TX. */
  const char *const *v = logfl_exch_def_cab_values (sac, LOGFL_CAB_BAND, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 2);
  g_assert_cmpstr (v[0], ==, "ALL");
  g_assert_cmpstr (v[1], ==, "LOW-BAND");
  v = logfl_exch_def_cab_values (sac, LOGFL_CAB_TRANSMITTER, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
  g_assert_cmpstr (v[0], ==, "ONE");

  /* Inside: the single bands, no Low Band; MULTI-MULTI's UNLIMITED. */
  v = logfl_exch_def_cab_values (sac, LOGFL_CAB_BAND, &sm);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 6);
  g_assert_true (g_strv_contains (v, "20M"));
  g_assert_false (g_strv_contains (v, "LOW-BAND"));
  g_assert_false (g_strv_contains (v, "160M"));
  v = logfl_exch_def_cab_values (sac, LOGFL_CAB_TRANSMITTER, &sm);
  g_assert_true (g_strv_contains (v, "UNLIMITED"));

  /* An unresolved seat reads as outside — the seat the preset is written
   * from. A tag without an _inside list is the same for both seats. */
  v = logfl_exch_def_cab_values (sac, LOGFL_CAB_BAND, NULL);
  g_assert_cmpstr (v[1], ==, "LOW-BAND");
  g_assert_true (logfl_exch_def_cab_values (sac, LOGFL_CAB_POWER, &sm) ==
                 logfl_exch_def_cab_values (sac, LOGFL_CAB_POWER, &ok));

  /* The sponsor's header has no assisted tag: an empty list, not "no
   * rule". The overlay carries SAC's own WIRE-ONLY. */
  v = logfl_exch_def_cab_values (sac, LOGFL_CAB_ASSISTED, &ok);
  g_assert_nonnull (v);
  g_assert_null (v[0]);
  v = logfl_exch_def_cab_values (sac, LOGFL_CAB_OVERLAY, &ok);
  g_assert_true (g_strv_contains (v, "WIRE-ONLY"));

  /* Round trip: both seats' lists and the empty list survive. */
  char *text = logfl_exch_def_serialize (sac);
  LogflExchDef *back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  for (int t = 0; t < LOGFL_CAB_N_TAGS; t++)
    {
      g_assert_true ((sac->cab[t] == NULL) == (back->cab[t] == NULL));
      g_assert_true ((sac->cab_inside[t] == NULL) ==
                     (back->cab_inside[t] == NULL));
      if (sac->cab[t])
        g_assert_true (g_strv_equal ((const char *const *) sac->cab[t],
                                     (const char *const *) back->cab[t]));
      if (sac->cab_inside[t])
        g_assert_true (
            g_strv_equal ((const char *const *) sac->cab_inside[t],
                          (const char *const *) back->cab_inside[t]));
    }
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (sac);

  /* No single-band category exists in these four — the list is ALL and
   * nothing else, whatever the log looks like. */
  static const char *const all_band_only[] =
    { "IARU HF", "WAE DX", "WAE DX RTTY", "EUHFC" };
  for (gsize i = 0; i < G_N_ELEMENTS (all_band_only); i++)
    {
      LogflExchDef *d = logfl_exch_def_parse (
          preset_named (all_band_only[i])->exch_def, &err);
      g_assert_no_error (err);
      v = logfl_exch_def_cab_values (d, LOGFL_CAB_BAND, &ok);
      g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
      g_assert_cmpstr (v[0], ==, "ALL");
      logfl_exch_def_free (d);
    }

  /* Assisted is a category of its own in CQ WW: listed, so it cannot be
   * left out. WAE has no QRP; CVA brings its own DUAL. */
  LogflExchDef *d =
      logfl_exch_def_parse (preset_named ("CQ WW")->exch_def, &err);
  g_assert_no_error (err);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_ASSISTED, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 2);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_MODE, &ok);
  g_assert_false (g_strv_contains (v, "MIXED"));
  logfl_exch_def_free (d);
  d = logfl_exch_def_parse (preset_named ("WAE DX")->exch_def, &err);
  g_assert_no_error (err);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_POWER, &ok);
  g_assert_false (g_strv_contains (v, "QRP"));
  /* DARC says nothing on transmitters: no rule, the v3 list stays. */
  g_assert_null (logfl_exch_def_cab_values (d, LOGFL_CAB_TRANSMITTER, &ok));
  logfl_exch_def_free (d);
  /* The RTTY part: the same categories (rules §3), its one mode. */
  d = logfl_exch_def_parse (preset_named ("WAE DX RTTY")->exch_def, &err);
  g_assert_no_error (err);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_MODE, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
  g_assert_cmpstr (v[0], ==, "RTTY");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_POWER, &ok);
  g_assert_false (g_strv_contains (v, "QRP"));
  g_assert_null (logfl_exch_def_cab_values (d, LOGFL_CAB_TRANSMITTER, &ok));
  logfl_exch_def_free (d);
  d = logfl_exch_def_parse (preset_named ("CVA DX")->exch_def, &err);
  g_assert_no_error (err);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_BAND, &ok);
  g_assert_true (g_strv_contains (v, "DUAL"));
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_STATION, &ok);
  g_assert_true (g_strv_contains (v, "EXPEDITION"));
  logfl_exch_def_free (d);
  /* LZ DX: all band or one of 80-10 m, a QRP class, MIXED first, one
   * transmitter and no assisted tag; the rules name no checklog, so the
   * operator tag has no rule. */
  d = logfl_exch_def_parse (preset_named ("LZ DX")->exch_def, &err);
  g_assert_no_error (err);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_BAND, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 6);
  g_assert_cmpstr (v[0], ==, "ALL");
  g_assert_false (g_strv_contains (v, "160M"));
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_POWER, &ok);
  g_assert_true (g_strv_contains (v, "QRP"));
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_MODE, &ok);
  g_assert_cmpstr (v[0], ==, "MIXED");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_TRANSMITTER, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
  g_assert_cmpstr (v[0], ==, "ONE");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_ASSISTED, &ok);
  g_assert_nonnull (v);
  g_assert_null (v[0]);
  g_assert_null (logfl_exch_def_cab_values (d, LOGFL_CAB_OPERATOR, &ok));
  logfl_exch_def_free (d);
  /* ARRL 10 m: the one band, MIXED first, Unlimited as the assisted tag,
   * the Limited Antennas overlay under the word ARRL's logs carry, a
   * checklog — and no rule for the station tag. */
  d = logfl_exch_def_parse (preset_named ("ARRL 10 m")->exch_def, &err);
  g_assert_no_error (err);
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_BAND, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
  g_assert_cmpstr (v[0], ==, "10M");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_MODE, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 3);
  g_assert_cmpstr (v[0], ==, "MIXED");
  g_assert_true (g_strv_contains (v, "SSB"));
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_POWER, &ok);
  g_assert_true (g_strv_contains (v, "QRP"));
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_ASSISTED, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 2);
  g_assert_cmpstr (v[0], ==, "ASSISTED");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_TRANSMITTER, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
  g_assert_cmpstr (v[0], ==, "ONE");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_OVERLAY, &ok);
  g_assert_cmpuint (g_strv_length ((char **) v), ==, 1);
  g_assert_cmpstr (v[0], ==, "LIMITED");
  v = logfl_exch_def_cab_values (d, LOGFL_CAB_OPERATOR, &ok);
  g_assert_true (g_strv_contains (v, "CHECKLOG"));
  g_assert_null (logfl_exch_def_cab_values (d, LOGFL_CAB_STATION, &ok));
  logfl_exch_def_free (d);

  /* Custom carries no rule at all. */
  d = logfl_exch_def_parse (preset_named ("Custom")->exch_def, &err);
  g_assert_no_error (err);
  for (int t = 0; t < LOGFL_CAB_N_TAGS; t++)
    g_assert_null (logfl_exch_def_cab_values (d, (LogflCabTag) t, &ok));
  logfl_exch_def_free (d);

  /* Inside of what? An _inside list needs the entity list… */
  g_assert_null (logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "[cabrillo]\nband=ALL;\nband_inside=ALL;20M;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err));
  g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
  g_clear_error (&err);
  /* …and a value lands on a header line: one token, nothing else. */
  g_assert_null (logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "[cabrillo]\nband=ALL;LOW BAND;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err));
  g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
  g_clear_error (&err);
}

/* Contests made before the lists existed get them by their whole ADIF id. */
static void
test_backfill_cab (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  static const char *OLD_DEF =
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n";

  LogflContest *sac = mk_contest (s, "SAC SSB 2026", "SAC-SSB", OLD_DEF);
  /* CQ WW RTTY is a contest of its own: its own scoring rule (a same-
   * country QSO scores 1, never 0) and RTTY-only category lists, never
   * the CW/SSB ones — the bare CQ-WW prefix must not swallow it. */
  LogflContest *rtty = mk_contest (s, "CQ WW RTTY", "CQ-WW-RTTY", OLD_DEF);
  /* The operator switched the validity rule off: the lists still come,
   * minus the _inside keys, which a def without the entity list cannot
   * carry. */
  LogflContest *own = mk_contest (s, "SAC for fun", "SAC-CW",
      "[exchange]\ntx_serial=true\nfields=nr;\ncounts=all\n"
      "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n");
  /* An operator's own [cabrillo] group is left alone. */
  LogflContest *edited = mk_contest (s, "EUHFC my way", "EU-HF",
      "[exchange]\ntx_serial=false\nfields=year;\ncounts=eu-only\n"
      "points=default=1;\nmult=exch\n"
      "[cabrillo]\nband=ALL;20M;\n"
      "[field:year]\nlabel=Year\ntype=text\n");
  /* LZ DX made by hand: the id with the space finds its scoring rule and
   * its lists like any other. */
  LogflContest *lzdx = mk_contest (s, "LZ DX by hand", "LZ DX",
      "[exchange]\ntx_serial=false\nfields=exch;\n"
      "[field:exch]\nlabel=Zone/District\ntype=auto\nadif_num=ITUZ\n");
  /* ARRL 10 m made by hand gets its rule, the per-mode scope included —
   * while the 10 GHz and Up contest, whose id merely starts the same,
   * gets nothing of it. */
  LogflContest *arrl10 = mk_contest (s, "ARRL 10 m by hand", "ARRL-10",
      "[exchange]\ntx_serial=true\nfields=exch;\n"
      "[field:exch]\nlabel=Nr/State\ntype=auto\n");
  LogflContest *ghz = mk_contest (s, "10 GHz and Up", "ARRL-10-GHZ", OLD_DEF);

  g_assert_cmpuint (logfl_contest_backfill_validity (s, &err), ==, 5);
  g_assert_no_error (err);

  LogflContest *back = logfl_store_contest_get (s, sac->id, &err);
  LogflExchDef *def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_true (g_strv_contains (
      (const char *const *) def->cab[LOGFL_CAB_BAND], "LOW-BAND"));
  g_assert_nonnull (def->cab_inside[LOGFL_CAB_BAND]);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, rtty->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_nonnull (def->points);
  g_assert_false (def->zero_own_country);
  const LogflPtsTerm *own_pts = &g_array_index (def->points, LogflPtsTerm, 0);
  g_assert_cmpint (own_pts->kind, ==, LOGFL_PTS_OWN_COUNTRY);
  g_assert_cmpint (own_pts->points, ==, 1);
  g_assert_true (def->mult & LOGFL_MULT_EXCH_TEXT);
  g_assert_cmpstr (def->mult_exch_text_from[0], ==, "K");
  g_assert_cmpstr (def->cab[LOGFL_CAB_MODE][0], ==, "RTTY");
  g_assert_null (def->cab[LOGFL_CAB_MODE][1]);
  g_assert_false (g_strv_contains (
      (const char *const *) def->cab[LOGFL_CAB_BAND], "160M"));
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, own->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_nonnull (def->cab[LOGFL_CAB_BAND]);
  g_assert_null (def->cab_inside[LOGFL_CAB_BAND]);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, edited->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (g_strv_length (def->cab[LOGFL_CAB_BAND]), ==, 2);
  g_assert_null (def->cab[LOGFL_CAB_POWER]);
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, lzdx->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_nonnull (def->points);
  const LogflPtsTerm *lz_pts = &g_array_index (def->points, LogflPtsTerm, 0);
  g_assert_cmpint (lz_pts->kind, ==, LOGFL_PTS_COUNTRY);
  g_assert_cmpstr (lz_pts->arg, ==, "LZ");
  g_assert_cmpint (lz_pts->points, ==, 10);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_ZONE | LOGFL_MULT_EXCH_TEXT);
  g_assert_cmpstr (def->mult_exch_text_from[0], ==, "LZ");
  g_assert_cmpstr (def->cab[LOGFL_CAB_MODE][0], ==, "MIXED");
  g_assert_false (g_strv_contains (
      (const char *const *) def->cab[LOGFL_CAB_BAND], "160M"));
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, arrl10->id, &err);
  def = logfl_exch_def_parse (back->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_nonnull (def->points);
  const LogflPtsTerm *cw_pts = &g_array_index (def->points, LogflPtsTerm, 0);
  g_assert_cmpint (cw_pts->kind, ==, LOGFL_PTS_MODE);
  g_assert_cmpstr (cw_pts->arg, ==, "CW");
  g_assert_cmpint (cw_pts->points, ==, 4);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_EXCH_TEXT | LOGFL_MULT_DXCC);
  g_assert_cmpuint (g_strv_length (def->mult_dxcc_except), ==, 5);
  g_assert_true (def->mult_per_contest);
  g_assert_true (def->mult_per_mode);
  g_assert_cmpstr (def->cab[LOGFL_CAB_BAND][0], ==, "10M");
  g_assert_cmpstr (def->cab[LOGFL_CAB_OVERLAY][0], ==, "LIMITED");
  logfl_exch_def_free (def);
  logfl_contest_free (back);

  back = logfl_store_contest_get (s, ghz->id, &err);
  g_assert_cmpstr (back->exch_def, ==, OLD_DEF);
  logfl_contest_free (back);

  g_assert_cmpuint (logfl_contest_backfill_validity (s, &err), ==, 0);
  g_assert_no_error (err);

  logfl_contest_free (arrl10);
  logfl_contest_free (ghz);
  logfl_contest_free (sac);
  logfl_contest_free (rtty);
  logfl_contest_free (own);
  logfl_contest_free (edited);
  logfl_contest_free (lzdx);
  logfl_store_close (s);
}

static void
test_presets (void)
{
  guint n = 0;
  const LogflContestPreset *p = logfl_contest_presets (&n);
  g_assert_cmpuint (n, >=, 5);

  for (guint i = 0; i < n; i++)
    {
      GError *err = NULL;
      g_assert_nonnull (p[i].name);
      LogflExchDef *def = logfl_exch_def_parse (p[i].exch_def, &err);
      g_assert_no_error (err);
      g_assert_cmpuint (def->fields->len, >=, 1);
      logfl_exch_def_free (def);
    }

  /* CQ WW routes the zone into CQZ. */
  g_assert_cmpstr (p[0].name, ==, "CQ WW");
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (p[0].exch_def, &err);
  g_assert_no_error (err);
  LogflExchField *f = def->fields->pdata[0];
  g_assert_cmpstr (f->adif_num, ==, "CQZ");
  g_assert_false (def->tx_serial);
  logfl_exch_def_free (def);

  /* EUHFC: the year of first licence is TEXT — "01" (2001) must keep its
   * leading zero instead of turning into a serial. */
  gboolean euhfc = FALSE;
  for (guint i = 0; i < n; i++)
    if (g_strcmp0 (p[i].name, "EUHFC") == 0)
      {
        euhfc = TRUE;
        g_assert_cmpstr (p[i].adif_id, ==, "EU-HF");
        def = logfl_exch_def_parse (p[i].exch_def, &err);
        g_assert_no_error (err);
        f = def->fields->pdata[0];
        g_assert_cmpint (f->type, ==, LOGFL_EXCH_TEXT);
        g_assert_false (def->tx_serial);
        logfl_exch_def_free (def);
      }
  g_assert_true (euhfc);

  /* WAE/SARTG are serial contests; CVA's continent/state is TEXT (a PY
   * state like "SP" must never be reinterpreted as a number). */
  gboolean wae = FALSE, waertty = FALSE, cva = FALSE, sartg = FALSE,
           yodx = FALSE, lzdx = FALSE, arrl10 = FALSE;
  for (guint i = 0; i < n; i++)
    {
      LogflExchFieldType want;
      gboolean want_serial;
      if (g_strcmp0 (p[i].name, "WAE DX") == 0)
        {
          wae = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "DARC-WAEDC-CW");
          want = LOGFL_EXCH_SERIAL;
          want_serial = TRUE;
        }
      else if (g_strcmp0 (p[i].name, "WAE DX RTTY") == 0)
        {
          waertty = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "DARC-WAEDC-RTTY");
          want = LOGFL_EXCH_SERIAL;
          want_serial = TRUE;
        }
      else if (g_strcmp0 (p[i].name, "CVA DX") == 0)
        {
          cva = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "CVA-DX-CW");
          want = LOGFL_EXCH_TEXT;
          want_serial = FALSE;
        }
      else if (g_strcmp0 (p[i].name, "YO DX") == 0)
        {
          /* Mixed exchange: a YO county is text, a DX serial is digits. */
          yodx = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "YOHFDX");
          want = LOGFL_EXCH_AUTO;
          want_serial = TRUE;
        }
      else if (g_strcmp0 (p[i].name, "LZ DX") == 0)
        {
          /* Mixed exchange again: an ITU zone is digits, an LZ district
           * text — and we send our zone, never a serial. */
          lzdx = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "LZ DX");
          want = LOGFL_EXCH_AUTO;
          want_serial = FALSE;
        }
      else if (g_strcmp0 (p[i].name, "ARRL 10 m") == 0)
        {
          /* Mixed once more: a state or province from W/VE/XE, a serial
           * from other DX — and a serial is what we send. */
          arrl10 = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "ARRL-10");
          want = LOGFL_EXCH_AUTO;
          want_serial = TRUE;
        }
      else if (g_strcmp0 (p[i].name, "SARTG WW RTTY") == 0)
        {
          sartg = TRUE;
          g_assert_cmpstr (p[i].adif_id, ==, "SARTG-RTTY");
          want = LOGFL_EXCH_SERIAL;
          want_serial = TRUE;
        }
      else
        continue;
      def = logfl_exch_def_parse (p[i].exch_def, &err);
      g_assert_no_error (err);
      f = def->fields->pdata[0];
      g_assert_cmpint (f->type, ==, want);
      g_assert_cmpint (def->tx_serial, ==, want_serial);
      logfl_exch_def_free (def);
    }
  g_assert_true (wae && waertty && cva && sartg && yodx && lzdx && arrl10);

  /* YO DX: everyone works everyone and no QSO scores zero from an OK seat
   * (rules §6.1) — the preset must carry no validity rule at all. */
  def = logfl_exch_def_parse (preset_named ("YO DX")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_false (def->zero_own_country);
  g_assert_true (((LogflExchField *) def->fields->pdata[0])->required);
  logfl_exch_def_free (def);

  /* LZ DX: the zone goes to ITUZ like in IARU HF; everyone works everyone
   * and nothing scores zero (lzdx.bfra.bg rules) — no validity rule; the
   * district is counted from LZ stations alone. */
  def = logfl_exch_def_parse (preset_named ("LZ DX")->exch_def, &err);
  g_assert_no_error (err);
  f = def->fields->pdata[0];
  g_assert_cmpstr (f->adif_num, ==, "ITUZ");
  g_assert_true (f->required);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_false (def->zero_own_country);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_ZONE | LOGFL_MULT_EXCH_TEXT);
  g_assert_cmpuint (g_strv_length (def->mult_exch_text_from), ==, 1);
  g_assert_cmpstr (def->mult_exch_text_from[0], ==, "LZ");
  logfl_exch_def_free (def);

  /* ARRL 10 m: everyone works everyone, nothing scores zero; the points
   * go by mode, the multipliers count once per mode, and the entities
   * whose stations send a state — Alaska and Hawaii among them — are the
   * very ones the DXCC source leaves out. The exchange stays in SRX /
   * SRX_STRING: a serial or a state, as received. */
  def = logfl_exch_def_parse (preset_named ("ARRL 10 m")->exch_def, &err);
  g_assert_no_error (err);
  f = def->fields->pdata[0];
  g_assert_cmpstr (f->adif_num, ==, "SRX");
  g_assert_cmpstr (f->adif_text, ==, "SRX_STRING");
  g_assert_true (f->required);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_false (def->zero_own_country);
  g_assert_cmpuint (def->points->len, ==, 2);
  g_assert_cmpint (g_array_index (def->points, LogflPtsTerm, 0).kind, ==,
                   LOGFL_PTS_MODE);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_EXCH_TEXT | LOGFL_MULT_DXCC);
  static const char *const arrl_states[] = { "K", "KL", "KH6", "VE", "XE",
                                             NULL };
  g_assert_true (g_strv_equal (
      (const char *const *) def->mult_exch_text_from, arrl_states));
  g_assert_true (g_strv_equal (
      (const char *const *) def->mult_dxcc_except, arrl_states));
  g_assert_true (def->mult_per_contest);
  g_assert_true (def->mult_per_mode);
  logfl_exch_def_free (def);

  /* FT Challenge: no ADIF id, for ADIF lists none — the sponsor's CONTEST
   * value rides in the definition. The grid is the exchange, in GRIDSQUARE,
   * and not required: a station may never send it, and the Cabrillo line
   * then carries ZZ00. A station counts once per band; a point plus one
   * per 3000 km, the grid fields for multipliers, once per band. */
  const LogflContestPreset *ftc = preset_named ("FT Challenge");
  g_assert_nonnull (ftc);
  g_assert_null (ftc->adif_id);
  def = logfl_exch_def_parse (ftc->exch_def, &err);
  g_assert_no_error (err);
  g_assert_false (def->tx_serial);
  g_assert_cmpuint (def->fields->len, ==, 1);
  f = def->fields->pdata[0];
  g_assert_cmpint (f->type, ==, LOGFL_EXCH_TEXT);
  g_assert_cmpstr (f->adif_text, ==, "GRIDSQUARE");
  g_assert_false (f->required);
  g_assert_cmpstr (f->cab_placeholder, ==, "ZZ00");
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_false (def->zero_own_country);
  g_assert_true (def->dup_any_mode);
  g_assert_cmpuint (def->points->len, ==, 1);
  g_assert_cmpint (g_array_index (def->points, LogflPtsTerm, 0).kind, ==,
                   LOGFL_PTS_GRID_KM);
  g_assert_cmpstr (g_array_index (def->points, LogflPtsTerm, 0).arg, ==,
                   "3000");
  g_assert_cmpint (g_array_index (def->points, LogflPtsTerm, 0).points, ==, 1);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_GRID_FIELD);
  g_assert_false (def->mult_per_contest);
  g_assert_false (def->mult_per_mode);
  g_assert_cmpstr (def->cab_contest, ==, "FT-CHALLENGE");
  g_assert_cmpstr (def->cab[LOGFL_CAB_MODE][0], ==, "DIGI");
  g_assert_cmpstr (def->cab[LOGFL_CAB_POWER][0], ==, "LOW");
  g_assert_cmpstr (def->cab[LOGFL_CAB_BAND][0], ==, "ALL");
  /* … and all of it survives the round trip the contest dialog puts a
   * definition through. */
  char *ftc_text = logfl_exch_def_serialize (def);
  logfl_exch_def_free (def);
  def = logfl_exch_def_parse (ftc_text, &err);
  g_assert_no_error (err);
  g_free (ftc_text);
  g_assert_true (def->dup_any_mode);
  g_assert_cmpint (g_array_index (def->points, LogflPtsTerm, 0).kind, ==,
                   LOGFL_PTS_GRID_KM);
  g_assert_cmpstr (g_array_index (def->points, LogflPtsTerm, 0).arg, ==,
                   "3000");
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_GRID_FIELD);
  g_assert_cmpstr (def->cab_contest, ==, "FT-CHALLENGE");
  g_assert_cmpstr (((LogflExchField *) def->fields->pdata[0])->cab_placeholder,
                   ==, "ZZ00");
  g_assert_true (logfl_exch_def_takes_ft (def));
  logfl_exch_def_free (def);

  /* CQ WW RTTY: the zone plus an optional W/VE QTH (TEXT, so "05 MA" and
   * "ON" stay what they are), everyone works everyone and a same-country
   * QSO scores 1 — never the CW/SSB zero — with the QTH slot's Cabrillo
   * placeholder riding along in the definition. */
  const LogflContestPreset *rtty = preset_named ("CQ WW RTTY");
  g_assert_nonnull (rtty);
  g_assert_cmpstr (rtty->adif_id, ==, "CQ-WW-RTTY");
  def = logfl_exch_def_parse (rtty->exch_def, &err);
  g_assert_no_error (err);
  g_assert_false (def->tx_serial);
  g_assert_cmpuint (def->fields->len, ==, 2);
  f = def->fields->pdata[0];
  g_assert_cmpint (f->type, ==, LOGFL_EXCH_NUMBER);
  g_assert_cmpstr (f->adif_num, ==, "CQZ");
  g_assert_true (f->required);
  g_assert_null (f->cab_placeholder);
  f = def->fields->pdata[1];
  g_assert_cmpint (f->type, ==, LOGFL_EXCH_TEXT);
  g_assert_cmpstr (f->adif_text, ==, "STATE");
  g_assert_false (f->required);
  g_assert_cmpstr (f->cab_placeholder, ==, "DX");
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ALL);
  g_assert_false (def->zero_own_country);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_CQZONE | LOGFL_MULT_COUNTRY
                                   | LOGFL_MULT_EXCH_TEXT);
  g_assert_cmpuint (g_strv_length (def->mult_exch_text_from), ==, 2);
  g_assert_cmpstr (def->mult_exch_text_from[1], ==, "VE");
  g_assert_cmpstr (def->cab[LOGFL_CAB_MODE][0], ==, "RTTY");
  g_assert_false (g_strv_contains (
      (const char *const *) def->cab[LOGFL_CAB_BAND], "160M"));
  logfl_exch_def_free (def);
}

static void
test_exch_apply (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=zone;nr;dist;\n"
      "[field:zone]\nlabel=Zone\ntype=number\nadif_num=CQZ\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n"
      "[field:dist]\nlabel=District\ntype=text\n", &err);
  g_assert_no_error (err);

  /* Full exchange: number → CQZ tag in extras AND mirrored into the string
   * column (Cabrillo + the table read only the exchange columns), serial →
   * srx, text → string; sent side gets serial + uppercased static exch. */
  LogflQso *q = logfl_qso_new ();
  const char *vals[] = { "15", "007", "apa" };
  logfl_exch_apply (def, vals, 3, "jn69", 12, q);
  g_assert_cmpint (q->stx, ==, 12);
  g_assert_cmpstr (q->stx_string, ==, "JN69");
  g_assert_cmpint (q->srx, ==, 7);
  g_assert_cmpstr (q->srx_string, ==, "15 APA");
  g_assert_nonnull (q->extras);
  g_assert_nonnull (strstr (q->extras, "<CQZ:2>15"));
  logfl_qso_free (q);

  /* A text field keeps digits textual (district "01" is not a serial);
   * empty/NULL values are skipped. */
  q = logfl_qso_new ();
  const char *vals2[] = { NULL, "", "01" };
  logfl_exch_apply (def, vals2, 3, NULL, 0, q);
  g_assert_cmpint (q->srx, ==, 0);
  g_assert_cmpstr (q->srx_string, ==, "01");
  g_assert_cmpint (q->stx, ==, 0);
  g_assert_null (q->stx_string);
  logfl_qso_free (q);
  logfl_exch_def_free (def);

  /* auto: digits → adif_num, text → adif_text (OK/OM DX both-ways). */
  def = logfl_exch_def_parse (
      "[exchange]\nfields=exch;\n[field:exch]\ntype=auto\n", &err);
  g_assert_no_error (err);
  q = logfl_qso_new ();
  const char *dx[] = { "042" };
  logfl_exch_apply (def, dx, 1, NULL, 0, q);
  g_assert_cmpint (q->srx, ==, 42);
  g_assert_null (q->srx_string);
  logfl_qso_free (q);
  q = logfl_qso_new ();
  const char *ok[] = { "apa" };
  logfl_exch_apply (def, ok, 1, NULL, 0, q);
  g_assert_cmpint (q->srx, ==, 0);
  g_assert_cmpstr (q->srx_string, ==, "APA");
  logfl_qso_free (q);
  logfl_exch_def_free (def);

  char *nr = logfl_exch_serial_format (7);
  g_assert_cmpstr (nr, ==, "007");
  g_free (nr);
  nr = logfl_exch_serial_format (1234);
  g_assert_cmpstr (nr, ==, "1234");
  g_free (nr);
}

/* What a commit of the table's Rcvd cell does to a QSO without a serial:
 * the typed text becomes srx_string, then the mirrored tags follow. */
static void
edit_rcvd (const LogflExchDef *def, LogflQso *q, const char *srx_string)
{
  g_free (q->srx_string);
  q->srx_string = g_strdup (srx_string);
  logfl_exch_remirror (def, q);
}

/* #33: the tags logging mirrored into extras follow an edit of the
 * received exchange — replaced, never appended, and dropped when the value
 * no longer routes there. */
static void
test_exch_remirror (void)
{
  GError *err = NULL;

  /* CQ WW: EA1KR's zone logged as 1, corrected to 14 (2026-10-26). A second
   * pass changes nothing; tags the def does not own stay byte for byte —
   * WSJT-X's <SRX_STRING> in extras too, and a value holding '<'. */
  LogflExchDef *def =
    logfl_exch_def_parse (preset_named ("CQ WW")->exch_def, &err);
  g_assert_no_error (err);
  LogflQso *q = logfl_qso_new ();
  const char *one[] = { "1" };
  logfl_exch_apply (def, one, 1, NULL, 0, q);
  g_assert_cmpstr (q->extras, ==, "<CQZ:1>1");
  edit_rcvd (def, q, "14");
  g_assert_cmpstr (q->srx_string, ==, "14");
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>14");
  logfl_exch_remirror (def, q);
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>14");
  g_free (q->extras);
  q->extras = g_strdup ("<OPERATOR:5>OK1BR<CQZ:2>14<SRX_STRING:3>a<b");
  edit_rcvd (def, q, "15");
  g_assert_cmpstr (q->extras, ==,
                   "<OPERATOR:5>OK1BR<SRX_STRING:3>a<b<CQZ:2>15");
  /* Text in the zone slot: no zone, no tag. */
  edit_rcvd (def, q, "DX");
  g_assert_cmpstr (q->extras, ==, "<OPERATOR:5>OK1BR<SRX_STRING:3>a<b");
  /* No def (a QSO outside any contest): extras untouched. */
  edit_rcvd (NULL, q, "16");
  g_assert_cmpstr (q->extras, ==, "<OPERATOR:5>OK1BR<SRX_STRING:3>a<b");
  logfl_qso_free (q);
  logfl_exch_def_free (def);

  /* IARU HF: a zone mirrors into ITUZ, a society does not — the tag goes
   * when the exchange turns to text and comes back with digits. */
  def = logfl_exch_def_parse (preset_named ("IARU HF")->exch_def, &err);
  g_assert_no_error (err);
  q = logfl_qso_new ();
  const char *zone28[] = { "28" };
  logfl_exch_apply (def, zone28, 1, NULL, 0, q);
  g_assert_cmpstr (q->extras, ==, "<ITUZ:2>28");
  edit_rcvd (def, q, "DARC");
  g_assert_null (q->extras);
  edit_rcvd (def, q, "27");
  g_assert_cmpstr (q->extras, ==, "<ITUZ:2>27");
  logfl_qso_free (q);
  logfl_exch_def_free (def);

  /* CQ WW RTTY, zone + state: "05 MA" edited to a DX zone loses STATE. A
   * W/VE that sent the state alone keeps it — the zone field passes the
   * text on — and gains CQZ once a zone is typed in front. */
  def = logfl_exch_def_parse (preset_named ("CQ WW RTTY")->exch_def, &err);
  g_assert_no_error (err);
  q = logfl_qso_new ();
  const char *w1[] = { "05", "MA" };
  logfl_exch_apply (def, w1, 2, NULL, 0, q);
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>05<STATE:2>MA");
  edit_rcvd (def, q, "05 NH");
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>05<STATE:2>NH");
  edit_rcvd (def, q, "14");
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>14");
  logfl_qso_free (q);
  q = logfl_qso_new ();
  const char *state_only[] = { NULL, "MA" };
  logfl_exch_apply (def, state_only, 2, NULL, 0, q);
  g_assert_cmpstr (q->srx_string, ==, "MA");
  g_assert_cmpstr (q->extras, ==, "<STATE:2>MA");
  edit_rcvd (def, q, "NH");
  g_assert_cmpstr (q->extras, ==, "<STATE:2>NH");
  edit_rcvd (def, q, "5 NH");
  g_assert_cmpstr (q->extras, ==, "<CQZ:1>5<STATE:2>NH");
  logfl_qso_free (q);
  logfl_exch_def_free (def);

  /* A serial between the fields: it sits in srx, not among the tokens, and
   * the field routing digits to SRX takes it — the district behind it
   * stays aligned. Without a serial the text passes the serial field. */
  def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=zone;nr;dist;\n"
      "[field:zone]\nlabel=Zone\ntype=number\nadif_num=CQZ\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n"
      "[field:dist]\nlabel=District\ntype=text\nadif_text=STATE\n", &err);
  g_assert_no_error (err);
  q = logfl_qso_new ();
  const char *full[] = { "15", "007", "apa" };
  logfl_exch_apply (def, full, 3, NULL, 0, q);
  g_assert_cmpint (q->srx, ==, 7);
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>15<STATE:3>APA");
  edit_rcvd (def, q, "16 APB");
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>16<STATE:3>APB");
  q->srx = 0;
  edit_rcvd (def, q, "16 APC");
  g_assert_cmpstr (q->extras, ==, "<CQZ:2>16<STATE:3>APC");
  logfl_qso_free (q);
  logfl_exch_def_free (def);
}

/* --- store -------------------------------------------------------------- */

static void
test_contest_crud (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  guint n_presets = 0;
  const LogflContestPreset *p = logfl_contest_presets (&n_presets);

  LogflContest *c = mk_contest (s, "  CQ WW CW 2026 ", "CQ-WW-CW",
                                p[0].exch_def);
  g_assert_cmpstr (c->name, ==, "CQ WW CW 2026");   /* stripped */
  g_assert_cmpint (c->created, >, 0);

  LogflContest *r = logfl_store_contest_get (s, c->id, &err);
  g_assert_no_error (err);
  g_assert_cmpstr (r->name, ==, "CQ WW CW 2026");
  g_assert_cmpstr (r->adif_id, ==, "CQ-WW-CW");
  g_assert_cmpstr (r->exch_def, ==, p[0].exch_def);
  g_assert_cmpint (r->created, ==, c->created);
  logfl_contest_free (r);

  g_free (c->my_exch);
  c->my_exch = g_strdup ("15");
  g_assert_true (logfl_store_contest_update (s, c, &err));
  r = logfl_store_contest_get (s, c->id, &err);
  g_assert_cmpstr (r->my_exch, ==, "15");
  logfl_contest_free (r);

  GPtrArray *l = logfl_store_contest_list (s, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (l->len, ==, 1);
  g_ptr_array_unref (l);

  /* Missing name/def → INVALID, nothing stored. */
  LogflContest *bad = logfl_contest_new ();
  bad->name = g_strdup ("x");
  g_assert_false (logfl_store_contest_add (s, bad, &err));
  g_assert_error (err, LOGFL_STORE_ERROR, LOGFL_STORE_ERROR_INVALID);
  g_clear_error (&err);
  logfl_contest_free (bad);

  /* Unknown id → NOT_FOUND. */
  g_assert_null (logfl_store_contest_get (s, 999, &err));
  g_assert_error (err, LOGFL_STORE_ERROR, LOGFL_STORE_ERROR_NOT_FOUND);
  g_clear_error (&err);
  g_assert_false (logfl_store_contest_delete (s, 999, FALSE, NULL, &err));
  g_assert_error (err, LOGFL_STORE_ERROR, LOGFL_STORE_ERROR_NOT_FOUND);
  g_clear_error (&err);

  logfl_contest_free (c);
  logfl_store_close (s);
}

static void
test_migrate_v1 (void)
{
  GError *err = NULL;
  char *dir = g_dir_make_tmp ("logfl-test-XXXXXX", &err);
  g_assert_no_error (err);
  char *path = g_build_filename (dir, "log.db", NULL);

  /* Hand-build a v1 file the way the app wrote them before contests. */
  sqlite3 *db = NULL;
  g_assert_cmpint (sqlite3_open (path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db,
      "CREATE TABLE qso ("
      "  id INTEGER PRIMARY KEY, ts INTEGER NOT NULL, call TEXT NOT NULL,"
      "  band TEXT NOT NULL, freq REAL, mode TEXT NOT NULL, submode TEXT,"
      "  rst_sent TEXT, rst_rcvd TEXT, gridsquare TEXT, name TEXT, qth TEXT,"
      "  tx_pwr REAL, comment TEXT, qsl_rcvd TEXT, qsl_sent TEXT,"
      "  lotw_qsl_rcvd TEXT, lotw_qsl_sent TEXT, eqsl_qsl_rcvd TEXT,"
      "  eqsl_qsl_sent TEXT, station_callsign TEXT, my_gridsquare TEXT,"
      "  extras TEXT);"
      "CREATE INDEX idx_qso_ts ON qso (ts DESC);"
      "CREATE INDEX idx_qso_call ON qso (call);"
      "CREATE INDEX idx_qso_call_band_mode ON qso (call, band, mode);"
      "PRAGMA user_version = 1;"
      "INSERT INTO qso (ts, call, band, mode)"
      " VALUES (1700000000, 'OK1ABC', '40m', 'CW');",
      NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);

  /* Open through the API: v1 → v2 migration must keep the data. */
  LogflStore *s = logfl_store_open (path, &err);
  g_assert_no_error (err);
  LogflQso *q = logfl_store_get (s, 1, &err);
  g_assert_no_error (err);
  g_assert_cmpstr (q->call, ==, "OK1ABC");
  g_assert_cmpint (q->contest_ref, ==, 0);
  g_assert_cmpint (q->stx, ==, 0);
  g_assert_null (q->srx_string);
  logfl_qso_free (q);

  /* And the contest machinery works in the migrated file. */
  guint np = 0;
  const LogflContestPreset *p = logfl_contest_presets (&np);
  LogflContest *c = mk_contest (s, "Test", NULL, p[1].exch_def);
  add_cqso (s, c->id, "DL1AA", "40m", "CW", 1700000100, 1);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_ALL), ==, 2);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_NONE), ==, 1);
  g_assert_cmpuint (count_scoped (s, c->id), ==, 1);
  logfl_contest_free (c);
  logfl_store_close (s);

  /* Reopen: already v2, no re-migration, data intact. */
  s = logfl_store_open (path, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_ALL), ==, 2);
  logfl_store_close (s);

  g_assert_cmpint (g_unlink (path), ==, 0);
  char *wal = g_strconcat (path, "-wal", NULL);
  char *shm = g_strconcat (path, "-shm", NULL);
  g_unlink (wal);
  g_unlink (shm);
  g_free (wal);
  g_free (shm);
  g_assert_cmpint (g_rmdir (dir), ==, 0);
  g_free (path);
  g_free (dir);
}

static void
test_serial_dup_scoping (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  const gint64 T = 1700000000;
  guint np = 0;
  const LogflContestPreset *p = logfl_contest_presets (&np);

  LogflContest *a = mk_contest (s, "A", NULL, p[1].exch_def);
  LogflContest *b = mk_contest (s, "B", NULL, p[1].exch_def);

  guint next = 0;
  g_assert_true (logfl_store_serial_next (s, a->id, &next, &err));
  g_assert_cmpuint (next, ==, 1);

  add_cqso (s, a->id, "OK1ABC", "40m", "CW", T + 10, 1);
  add_cqso (s, a->id, "OK1ABC", "20m", "CW", T + 20, 2);
  add_cqso (s, a->id, "DL1AA", "40m", "CW", T + 30, 3);
  add_cqso (s, b->id, "G3XYZ", "40m", "CW", T + 40, 1);
  add_cqso (s, 0, "OK1ABC", "40m", "CW", T + 50, 0);   /* main log */

  g_assert_true (logfl_store_serial_next (s, a->id, &next, &err));
  g_assert_cmpuint (next, ==, 4);
  g_assert_true (logfl_store_serial_next (s, b->id, &next, &err));
  g_assert_cmpuint (next, ==, 2);

  /* Dup is per contest, whole duration, normalized inputs. */
  gboolean dup;
  g_assert_true (logfl_store_contest_dup_check (s, a->id, "ok1abc", "40M",
                                                "cw", &dup, &err));
  g_assert_true (dup);
  g_assert_true (logfl_store_contest_dup_check (s, a->id, "OK1ABC", "15m",
                                                "CW", &dup, &err));
  g_assert_false (dup);
  /* The main-log OK1ABC 40m CW does not pollute contest B. */
  g_assert_true (logfl_store_contest_dup_check (s, b->id, "OK1ABC", "40m",
                                                "CW", &dup, &err));
  g_assert_false (dup);

  /* Scoping: all / main-only / per contest. */
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_ALL), ==, 5);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_NONE), ==, 1);
  g_assert_cmpuint (count_scoped (s, a->id), ==, 3);
  g_assert_cmpuint (count_scoped (s, b->id), ==, 1);

  /* Worked-B4 follows the scope: whole log, one contest, or main only.
   * OK1ABC sits 2× in contest A, 0× in B, 1× in the main log. */
  LogflWorkedB4 wb;
  g_assert_true (logfl_store_worked_b4 (s, LOGFL_QUERY_CONTEST_ALL, "OK1ABC",
                                        "40m", "CW", &wb, &err));
  g_assert_cmpuint (wb.n_total, ==, 3);
  g_assert_true (logfl_store_worked_b4 (s, a->id, "OK1ABC", "40m", "CW",
                                        &wb, &err));
  g_assert_cmpuint (wb.n_total, ==, 2);
  g_assert_cmpuint (wb.n_band, ==, 1);
  g_assert_cmpuint (wb.n_band_mode, ==, 1);
  /* Contest B never worked him — B4 must not leak in from elsewhere. */
  g_assert_true (logfl_store_worked_b4 (s, b->id, "OK1ABC", "40m", "CW",
                                        &wb, &err));
  g_assert_cmpuint (wb.n_total, ==, 0);
  g_assert_cmpint (wb.last_ts, ==, 0);
  g_assert_true (logfl_store_worked_b4 (s, LOGFL_QUERY_CONTEST_NONE, "OK1ABC",
                                        "40m", "CW", &wb, &err));
  g_assert_cmpuint (wb.n_total, ==, 1);

  LogflStoreStats st;
  g_assert_true (logfl_store_contest_stats (s, a->id, &st, &err));
  g_assert_cmpuint (st.n_qso, ==, 3);
  g_assert_cmpuint (st.n_calls, ==, 2);
  g_assert_cmpint (st.first_ts, ==, T + 10);
  g_assert_cmpint (st.last_ts, ==, T + 30);

  logfl_contest_free (a);
  logfl_contest_free (b);
  logfl_store_close (s);
}

static void
test_delete_semantics (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  const gint64 T = 1700000000;
  guint np = 0;
  const LogflContestPreset *p = logfl_contest_presets (&np);

  LogflContest *a = mk_contest (s, "A", NULL, p[1].exch_def);
  LogflContest *b = mk_contest (s, "B", NULL, p[1].exch_def);
  add_cqso (s, a->id, "OK1ABC", "40m", "CW", T + 10, 1);
  add_cqso (s, a->id, "DL1AA", "40m", "CW", T + 20, 2);
  add_cqso (s, b->id, "G3XYZ", "40m", "CW", T + 30, 1);
  add_cqso (s, 0, "F5AAA", "40m", "CW", T + 40, 0);

  /* Keep the QSOs: they fall back into the main log. */
  guint n = 0;
  g_assert_true (logfl_store_contest_delete (s, a->id, FALSE, &n, &err));
  g_assert_no_error (err);
  g_assert_cmpuint (n, ==, 2);
  g_assert_null (logfl_store_contest_get (s, a->id, &err));
  g_assert_error (err, LOGFL_STORE_ERROR, LOGFL_STORE_ERROR_NOT_FOUND);
  g_clear_error (&err);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_NONE), ==, 3);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_ALL), ==, 4);

  /* Delete including the QSOs. */
  g_assert_true (logfl_store_contest_delete (s, b->id, TRUE, &n, &err));
  g_assert_cmpuint (n, ==, 1);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_ALL), ==, 3);
  g_assert_cmpuint (count_scoped (s, LOGFL_QUERY_CONTEST_NONE), ==, 3);

  logfl_contest_free (a);
  logfl_contest_free (b);
  logfl_store_close (s);
}

/* --- ADIF --------------------------------------------------------------- */

static void
test_adif_roundtrip (void)
{
  GError *err = NULL;
  LogflStore *s1 = mem_store ();
  guint np = 0;
  const LogflContestPreset *p = logfl_contest_presets (&np);

  LogflContest *c = mk_contest (s1, "CQ WPX CW 2026", "CQ-WPX-CW",
                                p[1].exch_def);
  LogflQso *q = mk_qso ("OK1ABC", "40m", "CW", 1700000000);
  q->rst_sent = g_strdup ("599");
  q->contest_ref = c->id;
  q->stx = 1;
  q->srx = 42;
  g_assert_true (logfl_store_add (s1, q, &err));
  logfl_qso_free (q);
  q = mk_qso ("DL1AA", "40m", "CW", 1700000060);
  q->contest_ref = c->id;
  q->stx = 2;
  q->srx_string = g_strdup ("APA");
  g_assert_true (logfl_store_add (s1, q, &err));
  logfl_qso_free (q);

  /* Export (default query = everything) carries the contest fields. */
  guint n = 0;
  char *data = logfl_adif_export_data (s1, NULL, &n, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (n, ==, 2);
  g_assert_nonnull (strstr (data, "<CONTEST_ID:9>CQ-WPX-CW"));
  g_assert_nonnull (strstr (data, "<STX:1>1"));
  g_assert_nonnull (strstr (data, "<SRX:2>42"));
  g_assert_nonnull (strstr (data, "<SRX_STRING:3>APA"));

  /* Import into a fresh store: columns come back, CONTEST_ID survives in
   * extras (no auto-created contest — deliberate). */
  LogflStore *s2 = mem_store ();
  LogflAdifReport rep;
  g_assert_true (logfl_adif_import_data (s2, data, -1, 0, &rep, &err));
  g_assert_cmpuint (rep.n_imported, ==, 2);
  g_assert_cmpuint (rep.n_bad, ==, 0);

  LogflStoreQuery f = { .text = "OK1ABC" };
  GPtrArray *l = logfl_store_list (s2, &f, &err);
  g_assert_cmpuint (l->len, ==, 1);
  LogflQso *r = l->pdata[0];
  g_assert_cmpint (r->contest_ref, ==, 0);
  g_assert_cmpint (r->stx, ==, 1);
  g_assert_cmpint (r->srx, ==, 42);
  g_assert_nonnull (r->extras);
  g_assert_nonnull (strstr (r->extras, "<CONTEST_ID:9>CQ-WPX-CW"));
  g_ptr_array_unref (l);

  GPtrArray *cl = logfl_store_contest_list (s2, &err);
  g_assert_cmpuint (cl->len, ==, 0);
  g_ptr_array_unref (cl);

  /* Byte stability from here on: export(import(export)) is a fixpoint. */
  char *data2 = logfl_adif_export_data (s2, NULL, NULL, &err);
  LogflStore *s3 = mem_store ();
  g_assert_true (logfl_adif_import_data (s3, data2, -1, 0, &rep, &err));
  char *data3 = logfl_adif_export_data (s3, NULL, NULL, &err);
  g_assert_cmpstr (data2, ==, data3);

  g_free (data);
  g_free (data2);
  g_free (data3);
  logfl_contest_free (c);
  logfl_store_close (s1);
  logfl_store_close (s2);
  logfl_store_close (s3);
}

/* The window exports what it shows — a contest-scoped query must yield only
 * that contest's QSOs and CONTEST_NONE only the main log. Guards the engine
 * side of the 2026-08-09 bug where the UI exported the whole store. */
static void
test_adif_export_scoped (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  guint np = 0;
  const LogflContestPreset *p = logfl_contest_presets (&np);
  LogflContest *c = mk_contest (s, "CQ WPX CW 2026", "CQ-WPX-CW",
                                p[1].exch_def);

  LogflQso *q = mk_qso ("OK1ABC", "40m", "CW", 1700000000);
  q->contest_ref = c->id;
  g_assert_true (logfl_store_add (s, q, &err));
  logfl_qso_free (q);
  q = mk_qso ("G4XYZ", "20m", "SSB", 1700000100);
  g_assert_true (logfl_store_add (s, q, &err));
  logfl_qso_free (q);

  guint n = 0;
  LogflStoreQuery in_contest = { .contest = c->id };
  char *data = logfl_adif_export_data (s, &in_contest, &n, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (n, ==, 1);
  g_assert_nonnull (strstr (data, "<CALL:6>OK1ABC"));
  g_assert_null (strstr (data, "G4XYZ"));
  g_free (data);

  LogflStoreQuery main_log = { .contest = LOGFL_QUERY_CONTEST_NONE };
  data = logfl_adif_export_data (s, &main_log, &n, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (n, ==, 1);
  g_assert_nonnull (strstr (data, "<CALL:5>G4XYZ"));
  g_assert_null (strstr (data, "OK1ABC"));
  g_free (data);

  logfl_contest_free (c);
  logfl_store_close (s);
}

static void
test_adif_serial_quirks (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();

  /* Leading zeros normalize into the integer column; a non-numeric STX is
   * preserved verbatim in extras instead of being mangled. */
  const char *adi =
    "<CALL:6>OK1ABC<QSO_DATE:8>20260101<TIME_ON:4>1200<BAND:3>40m"
    "<MODE:2>CW<SRX:3>007<STX:5>00x12<EOR>";
  LogflAdifReport rep;
  g_assert_true (logfl_adif_import_data (s, adi, -1, 0, &rep, &err));
  g_assert_cmpuint (rep.n_imported, ==, 1);

  GPtrArray *l = logfl_store_list (s, NULL, &err);
  g_assert_cmpuint (l->len, ==, 1);
  LogflQso *q = l->pdata[0];
  g_assert_cmpint (q->srx, ==, 7);
  g_assert_cmpint (q->stx, ==, 0);
  g_assert_nonnull (q->extras);
  g_assert_nonnull (strstr (q->extras, "<STX:5>00x12"));
  g_ptr_array_unref (l);
  logfl_store_close (s);
}

/* --- LOG-3 scoring ------------------------------------------------------ */

static const char *cty_path;     /* data/cty.dat, argv[1] from meson */

static LogflCty *
load_cty (void)
{
  GError *err = NULL;
  LogflCty *c = logfl_cty_load (cty_path, &err);
  g_assert_no_error (err);
  g_assert_nonnull (c);
  return c;
}

/* A scored QSO; the array mirrors logfl_store_list order (newest FIRST),
 * so tests must prepend chronologically — or insert at index 0. */
static void
add_sqso (GPtrArray *a, gint64 id, const char *call, const char *band,
          const char *mode, const char *srx_string)
{
  LogflQso *q = mk_qso (call, band, mode, 1000 + id);
  q->id = id;
  q->srx_string = g_strdup (srx_string);
  g_ptr_array_insert (a, 0, q);
}

static const LogflQsoScore *
score_of (GHashTable *scores, gint64 id)
{
  const LogflQsoScore *sc = g_hash_table_lookup (scores, &id);
  g_assert_nonnull (sc);
  return sc;
}

static void
test_score_roundtrip (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "points=country:YO=8;own-country=1;same-cont=2;other-cont=3/6;\n"
      "mult=exch:YO+country\nmult_scope=contest\n"
      "mult_weight=80m:4;40m:3;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err);
  g_assert_no_error (err);
  g_assert_nonnull (def->points);
  g_assert_cmpuint (def->points->len, ==, 4);
  LogflPtsTerm *t = &g_array_index (def->points, LogflPtsTerm, 0);
  g_assert_cmpint (t->kind, ==, LOGFL_PTS_COUNTRY);
  g_assert_cmpstr (t->arg, ==, "YO");
  g_assert_cmpint (t->points, ==, 8);
  g_assert_cmpint (t->points_low, ==, 8);
  t = &g_array_index (def->points, LogflPtsTerm, 3);
  g_assert_cmpint (t->points, ==, 3);
  g_assert_cmpint (t->points_low, ==, 6);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_EXCH | LOGFL_MULT_COUNTRY);
  g_assert_cmpstr (def->mult_exch_from, ==, "YO");
  g_assert_true (def->mult_per_contest);
  g_assert_nonnull (def->mult_weight);
  g_assert_cmpint (
      GPOINTER_TO_INT (g_hash_table_lookup (def->mult_weight, "40m")),
      ==, 3);

  /* Serialize → parse keeps every scoring detail. */
  char *text = logfl_exch_def_serialize (def);
  LogflExchDef *back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (back->points->len, ==, 4);
  t = &g_array_index (back->points, LogflPtsTerm, 3);
  g_assert_cmpint (t->points_low, ==, 6);
  g_assert_cmpuint (back->mult, ==, def->mult);
  g_assert_cmpstr (back->mult_exch_from, ==, "YO");
  g_assert_true (back->mult_per_contest);
  g_assert_cmpint (
      GPOINTER_TO_INT (g_hash_table_lookup (back->mult_weight, "80m")),
      ==, 4);
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (def);

  /* The entity lists survive too — a serialize that fell back to
   * counts=all would turn "Scandinavians only" into "everyone counts". */
  def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "counts=entities: la, sm ,oh0\ncounts_name=Scandinavian\n"
      "points=default=1;\nmult=call-areas:LA,SM,OH0\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err);
  g_assert_no_error (err);
  g_assert_cmpint (def->counts, ==, LOGFL_COUNTS_ENTITIES);
  g_assert_cmpuint (g_strv_length (def->counts_entities), ==, 3);
  g_assert_cmpstr (def->counts_entities[1], ==, "SM");
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_CALL_AREAS);
  text = logfl_exch_def_serialize (def);
  back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  g_assert_cmpint (back->counts, ==, LOGFL_COUNTS_ENTITIES);
  g_assert_cmpuint (g_strv_length (back->counts_entities), ==, 3);
  g_assert_cmpstr (back->counts_entities[2], ==, "OH0");
  g_assert_cmpstr (back->counts_name, ==, "Scandinavian");
  g_assert_cmpuint (back->mult, ==, LOGFL_MULT_CALL_AREAS);
  g_assert_cmpuint (g_strv_length (back->mult_area_entities), ==, 3);
  g_assert_cmpstr (back->mult_area_entities[0], ==, "LA");
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (def);

  /* exch-text's entity list and a field's Cabrillo placeholder (CQ WW
   * RTTY) survive as well — dropped, the QTH of every DL would count and
   * the exported lines would lose their "DX". */
  def = logfl_exch_def_parse (
      "[exchange]\nfields=zone;qth;\n"
      "points=own-country=1;same-cont=2;other-cont=3;\n"
      "mult=cqzone+country+exch-text: k ,ve\n"
      "[field:zone]\ntype=number\nadif_num=CQZ\n"
      "[field:qth]\ntype=text\nadif_text=STATE\ncab_placeholder= DX \n",
      &err);
  g_assert_no_error (err);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_CQZONE | LOGFL_MULT_COUNTRY
                                   | LOGFL_MULT_EXCH_TEXT);
  g_assert_cmpstr (def->mult_exch_text_from[0], ==, "K");
  g_assert_cmpstr (def->mult_exch_text_from[1], ==, "VE");
  g_assert_null (def->mult_exch_text_from[2]);
  g_assert_null (((LogflExchField *) def->fields->pdata[0])->cab_placeholder);
  g_assert_cmpstr (((LogflExchField *) def->fields->pdata[1])->cab_placeholder,
                   ==, "DX");
  text = logfl_exch_def_serialize (def);
  back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (back->mult, ==, def->mult);
  g_assert_cmpuint (g_strv_length (back->mult_exch_text_from), ==, 2);
  g_assert_cmpstr (back->mult_exch_text_from[1], ==, "VE");
  g_assert_null (((LogflExchField *) back->fields->pdata[0])->cab_placeholder);
  g_assert_cmpstr (((LogflExchField *) back->fields->pdata[1])->cab_placeholder,
                   ==, "DX");
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (def);

  /* Points by mode, the DXCC source with the entities it leaves out, and
   * the per-mode scope (ARRL 10 m) — a scope lost on the way would hand a
   * mixed log half its multipliers, a lost exception one more for every W
   * worked. */
  def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=exch;\n"
      "points=mode: cw =4;mode:ssb=2;\n"
      "mult=exch-text:K,VE+dxcc-except: k ,ve\nmult_scope=mode\n"
      "[field:exch]\ntype=auto\n", &err);
  g_assert_no_error (err);
  g_assert_cmpuint (def->points->len, ==, 2);
  t = &g_array_index (def->points, LogflPtsTerm, 0);
  g_assert_cmpint (t->kind, ==, LOGFL_PTS_MODE);
  g_assert_cmpstr (t->arg, ==, "CW");
  g_assert_cmpint (t->points, ==, 4);
  t = &g_array_index (def->points, LogflPtsTerm, 1);
  g_assert_cmpint (t->kind, ==, LOGFL_PTS_MODE);
  g_assert_cmpstr (t->arg, ==, "SSB");
  g_assert_cmpint (t->points, ==, 2);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_EXCH_TEXT | LOGFL_MULT_DXCC);
  g_assert_cmpstr (def->mult_dxcc_except[0], ==, "K");
  g_assert_cmpstr (def->mult_dxcc_except[1], ==, "VE");
  g_assert_null (def->mult_dxcc_except[2]);
  g_assert_true (def->mult_per_contest);
  g_assert_true (def->mult_per_mode);
  text = logfl_exch_def_serialize (def);
  back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (back->points->len, ==, 2);
  t = &g_array_index (back->points, LogflPtsTerm, 1);
  g_assert_cmpint (t->kind, ==, LOGFL_PTS_MODE);
  g_assert_cmpstr (t->arg, ==, "SSB");
  g_assert_cmpuint (back->mult, ==, def->mult);
  g_assert_cmpuint (g_strv_length (back->mult_dxcc_except), ==, 2);
  g_assert_cmpstr (back->mult_dxcc_except[1], ==, "VE");
  g_assert_true (back->mult_per_contest);
  g_assert_true (back->mult_per_mode);
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (def);

  /* Per band and mode is the fourth scope; a bare dxcc leaves nobody
   * out. */
  def = logfl_exch_def_parse (
      "[exchange]\nfields=nr;\npoints=default=1;\n"
      "mult=dxcc\nmult_scope=band-mode\n"
      "[field:nr]\ntype=serial\n", &err);
  g_assert_no_error (err);
  g_assert_cmpuint (def->mult, ==, LOGFL_MULT_DXCC);
  g_assert_null (def->mult_dxcc_except);
  g_assert_false (def->mult_per_contest);
  g_assert_true (def->mult_per_mode);
  text = logfl_exch_def_serialize (def);
  back = logfl_exch_def_parse (text, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (back->mult, ==, LOGFL_MULT_DXCC);
  g_assert_null (back->mult_dxcc_except);
  g_assert_false (back->mult_per_contest);
  g_assert_true (back->mult_per_mode);
  g_free (text);
  logfl_exch_def_free (back);
  logfl_exch_def_free (def);
}

static void
test_score_errors (void)
{
  /* An unknown rule must fail the parse loudly, like counts= does —
   * silently scoring wrong is the one forbidden failure mode. */
  static const char *const bad[] = {
    "[exchange]\nfields=nr;\npoints=frobnicate=3;\n",
    "[exchange]\nfields=nr;\npoints=own-country;\n",
    "[exchange]\nfields=nr;\nmult=nonsense\n",
    "[exchange]\nfields=nr;\nmult=exch\nmult_scope=weekly\n",
    "[exchange]\nfields=nr;\nmult=exch\nmult_weight=80m:x;\n",
    /* An entity list that names nobody is a typo, not a rule. */
    "[exchange]\nfields=nr;\ncounts=entities:\n",
    "[exchange]\nfields=nr;\ncounts=entities: , ,\n",
    "[exchange]\nfields=nr;\nmult=call-areas\n",
    "[exchange]\nfields=nr;\nmult=call-areas:\n",
    "[exchange]\nfields=nr;\nmult=exch-text:\n",
    "[exchange]\nfields=nr;\nmult=exch-textual\n",
    "[exchange]\nfields=nr;\nmult=dxcc-except\n",
    "[exchange]\nfields=nr;\nmult=dxcc-except:\n",
    "[exchange]\nfields=nr;\nmult=dxccs\n",
    "[exchange]\nfields=nr;\nmult=dxcc\nmult_scope=mode-band\n",
    /* A mode term has to name its mode — and a name, not nothing. */
    "[exchange]\nfields=nr;\npoints=mode=4;\n",
    "[exchange]\nfields=nr;\npoints=mode:=4;\n",
    "[exchange]\nfields=nr;\npoints=mode: =4;\n",
    /* A placeholder lands on a QSO line: one token, nothing else. */
    "[exchange]\nfields=q;\n[field:q]\ntype=text\ncab_placeholder=D X\n",
    /* The step of a distance term: a whole number of km above zero. */
    "[exchange]\nfields=g;\npoints=grid-km=1;\n",
    "[exchange]\nfields=g;\npoints=grid-km:0=1;\n",
    "[exchange]\nfields=g;\npoints=grid-km:3000x=1;\n",
    "[exchange]\nfields=g;\nmult=grid-fields\n",
    /* Under a dup rule this build does not know it would score dupes. */
    "[exchange]\nfields=g;\ndup=mode\n",
    /* The CONTEST value heads the file a robot reads: A-Z, 0-9, hyphen. */
    "[exchange]\nfields=g;\n[cabrillo]\ncontest=FT CHALLENGE\n",
    "[exchange]\nfields=g;\n[cabrillo]\ncontest=ft-challenge\n",
  };
  for (gsize i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      GError *err = NULL;
      g_assert_null (logfl_exch_def_parse (bad[i], &err));
      g_assert_error (err, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE);
      g_clear_error (&err);
    }
}

static void
test_wpx_prefix (void)
{
  static const struct { const char *call, *pfx; } cases[] = {
    { "OK1BR", "OK1" },     { "N8ABC", "N8" },
    { "LY1000XX", "LY1000" }, { "7M4XYZ", "7M4" },
    { "XEFTJW", "XE0" },    { "PA/N8BJQ", "PA0" },
    { "K5DJ/1", "K1" },     { "OK1BR/P", "OK1" },
  };
  for (gsize i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      char *p = logfl_wpx_prefix (cases[i].call);
      g_assert_cmpstr (p, ==, cases[i].pfx);
      g_free (p);
    }
}

static void
test_score_yodx (void)
{
  GError *err = NULL;
  guint n = 0;
  const LogflContestPreset *p = logfl_contest_presets (&n);
  const char *yodx = NULL;
  for (guint i = 0; i < n; i++)
    if (g_strcmp0 (p[i].adif_id, "YOHFDX") == 0)
      yodx = p[i].exch_def;
  LogflExchDef *def = logfl_exch_def_parse (yodx, &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "YO3GCL", "20m", "CW", "BU");   /* 8 pts, YO + BU  */
  add_sqso (qsos, 2, "DL1AB", "20m", "CW", NULL);    /* 2 pts, DL       */
  add_sqso (qsos, 3, "K1AB", "20m", "CW", NULL);     /* 4 pts, K        */
  add_sqso (qsos, 4, "OK2XYZ", "20m", "CW", NULL);   /* 1 pt,  OK       */
  add_sqso (qsos, 5, "YO3GCL", "20m", "CW", "BU");   /* dupe: 0, none   */
  add_sqso (qsos, 6, "YR8D", "40m", "CW", "SV");     /* 8 pts, YO + SV
                                                        again — per band */
  add_sqso (qsos, 7, "CT7XX", "20m", "CW", NULL);    /* 2 pts, CT country */
  add_sqso (qsos, 8, "YO4NF", "20m", "CW", "CT");    /* 8 pts, CT county —
                                                        must NOT be
                                                        swallowed by the
                                                        Portugal prefix */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_true (tot.have_points);
  g_assert_true (tot.have_mult);
  g_assert_cmpint (tot.points, ==, 33);
  g_assert_cmpint (tot.mults, ==, 9);
  g_assert_cmpint (tot.total, ==, 297);
  g_assert_cmpstr (score_of (scores, 8)->mult, ==, "CT");

  g_assert_cmpint (score_of (scores, 1)->points, ==, 8);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "YO BU");
  g_assert_cmpint (score_of (scores, 4)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "OK");
  g_assert_cmpint (score_of (scores, 5)->points, ==, 0);
  g_assert_null (score_of (scores, 5)->mult);
  g_assert_cmpstr (score_of (scores, 6)->mult, ==, "YO SV");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

static void
test_score_cqww (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\nfields=zone;\nzero_own_country=true\n"
      "points=own-country=0;same-cont=1;other-cont=3;\n"
      "mult=cqzone+country\n"
      "[field:zone]\nlabel=Zone\ntype=number\nadif_num=CQZ\n", &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "OK2XYZ", "20m", "CW", "15");  /* 0 pts, mults 15+OK */
  add_sqso (qsos, 2, "DL1AB", "20m", "CW", "14");   /* 1 pt,  14 + DL    */
  add_sqso (qsos, 3, "K1AB", "20m", "CW", "5");     /* 3 pts, 5 + K      */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 4);
  g_assert_cmpint (tot.mults, ==, 6);
  g_assert_cmpint (tot.total, ==, 24);
  /* Zero-point own country still brought two multipliers — the CQ WW
   * trap the rules call out explicitly. */
  g_assert_cmpint (score_of (scores, 1)->points, ==, 0);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "OK 15");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* CQ WW RTTY from OK1BR (cqwwrtty.com/rules.htm IV, read 2026-09-26):
 * 1/2/3 points and nothing scores zero; zones + countries + the W/VE QTH,
 * each per band, the QTH from K and VE only. The preset itself is under
 * test, not a copy of its rule. */
static void
test_score_cqwwrtty (void)
{
  GError *err = NULL;
  LogflExchDef *def =
      logfl_exch_def_parse (preset_named ("CQ WW RTTY")->exch_def, &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "OK2XYZ", "20m", "RTTY", "15");    /* 1: OK 15     */
  add_sqso (qsos, 2, "DL1AB", "20m", "RTTY", "14");     /* 2: DL 14     */
  add_sqso (qsos, 3, "K1AB", "20m", "RTTY", "05 MA");   /* 3: K 5 MA    */
  add_sqso (qsos, 4, "K2XX", "20m", "RTTY", "05 NY");   /* 3: NY        */
  add_sqso (qsos, 5, "W1YY", "20m", "RTTY", "05 MA");   /* 3: nothing   */
  add_sqso (qsos, 6, "VE3XYZ", "20m", "RTTY", "04 ON"); /* 3: VE 4 ON   */
  /* Alaska is a country, never a state (IV.C note): "AK" must not count. */
  add_sqso (qsos, 7, "KL7AA", "20m", "RTTY", "01 AK");  /* 3: KL 1      */
  /* "DX" typed behind a DL zone, the way other loggers show it: no QTH. */
  add_sqso (qsos, 8, "DL2XX", "20m", "RTTY", "14 DX");  /* 2: nothing   */
  add_sqso (qsos, 9, "K1AB", "20m", "RTTY", "05 MA");   /* dupe: 0      */
  add_sqso (qsos, 10, "K1AB", "40m", "RTTY", "05 MA");  /* 3: K 5 MA — per band */
  add_sqso (qsos, 11, "K6ZZ", "20m", "RTTY", "03");     /* 3: 3, no QTH copied */
  /* The state alone, no zone sent (what came on air 2026-09-26): the
   * state names the zone — cty would say 5 for VE7AB and W6ABC alike. */
  add_sqso (qsos, 12, "VE7AB", "20m", "RTTY", "BC");    /* 3: BC (zone 3
                                                           is K6ZZ's) */
  add_sqso (qsos, 13, "W6ABC", "40m", "RTTY", "CA");    /* 3: 3 CA      */
  /* QC spans zones 2 and 5: cty by prefix decides (VE2 → 5, taken on
   * 40 m by K1AB already). */
  add_sqso (qsos, 14, "VE2XYZ", "40m", "RTTY", "QC");   /* 3: VE QC     */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 35);
  g_assert_cmpint (tot.mults, ==, 22);
  g_assert_cmpint (tot.total, ==, 770);
  g_assert_cmpint (score_of (scores, 1)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "OK 15");
  g_assert_cmpint (score_of (scores, 2)->points, ==, 2);
  g_assert_cmpint (score_of (scores, 3)->points, ==, 3);
  g_assert_cmpstr (score_of (scores, 3)->mult, ==, "K 5 MA");
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "NY");
  g_assert_null (score_of (scores, 5)->mult);
  g_assert_cmpstr (score_of (scores, 6)->mult, ==, "VE 4 ON");
  g_assert_cmpstr (score_of (scores, 7)->mult, ==, "KL 1");
  g_assert_cmpint (score_of (scores, 8)->points, ==, 2);
  g_assert_null (score_of (scores, 8)->mult);
  g_assert_cmpint (score_of (scores, 9)->points, ==, 0);
  g_assert_null (score_of (scores, 9)->mult);
  g_assert_cmpstr (score_of (scores, 10)->mult, ==, "K 5 MA");
  g_assert_cmpstr (score_of (scores, 11)->mult, ==, "3");
  g_assert_cmpstr (score_of (scores, 12)->mult, ==, "BC");
  g_assert_cmpstr (score_of (scores, 13)->mult, ==, "3 CA");
  g_assert_cmpstr (score_of (scores, 14)->mult, ==, "VE QC");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* The W/VE QTH → CQ zone table against the WAZ definitions
 * (cqww.com/cq_waz_list.htm): every code of the sponsor's list (rules
 * IV.C.3) but the two split ones names a zone; nothing else does. */
static void
test_waz_zone (void)
{
  static const char *const us[] = {
    "CT", "ME", "MA", "NH", "RI", "VT", "NJ", "NY", "DE", "DC", "MD", "PA",
    "AL", "FL", "GA", "KY", "NC", "SC", "TN", "VA", "AR", "LA", "MS", "NM",
    "OK", "TX", "CA", "AZ", "ID", "MT", "NV", "OR", "UT", "WA", "WY", "MI",
    "OH", "WV", "IL", "IN", "WI", "CO", "IA", "KS", "MN", "MO", "NE", "ND",
    "SD", NULL };
  guint n = 0;
  for (const char *const *s = us; *s; s++, n++)
    g_assert_cmpint (logfl_waz_zone_of_qth (*s), >, 0);
  g_assert_cmpuint (n, ==, 49);           /* 48 states + DC */
  g_assert_cmpint (logfl_waz_zone_of_qth ("CA"), ==, 3);
  g_assert_cmpint (logfl_waz_zone_of_qth ("WA"), ==, 3);
  g_assert_cmpint (logfl_waz_zone_of_qth ("MT"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("TX"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("KY"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("OH"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("WV"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("FL"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("DC"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("ma"), ==, 5);   /* any case */
  /* Canada: 12 of the 14 areas name a zone, QC and NU are split. */
  g_assert_cmpint (logfl_waz_zone_of_qth ("BC"), ==, 3);
  g_assert_cmpint (logfl_waz_zone_of_qth ("AB"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("SK"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("MB"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("ON"), ==, 4);
  g_assert_cmpint (logfl_waz_zone_of_qth ("NB"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("NS"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("PEI"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("NF"), ==, 5);
  g_assert_cmpint (logfl_waz_zone_of_qth ("LB"), ==, 2);
  g_assert_cmpint (logfl_waz_zone_of_qth ("YT"), ==, 1);
  g_assert_cmpint (logfl_waz_zone_of_qth ("NWT"), ==, 1);
  g_assert_cmpint (logfl_waz_zone_of_qth ("QC"), ==, 0);
  g_assert_cmpint (logfl_waz_zone_of_qth ("NU"), ==, 0);
  /* Not a W/VE QTH: Alaska and Hawaii are countries (IV.C note), "DX" is
   * the placeholder, a zone is no QTH. */
  g_assert_cmpint (logfl_waz_zone_of_qth ("AK"), ==, 0);
  g_assert_cmpint (logfl_waz_zone_of_qth ("HI"), ==, 0);
  g_assert_cmpint (logfl_waz_zone_of_qth ("DX"), ==, 0);
  g_assert_cmpint (logfl_waz_zone_of_qth ("05"), ==, 0);
  g_assert_cmpint (logfl_waz_zone_of_qth (""), ==, 0);
  g_assert_cmpint (logfl_waz_zone_of_qth (NULL), ==, 0);
}

/* The zone an exchange came without, for the exporters: only a def whose
 * first field is the CQ zone, only when text sits where the zone should,
 * from the QTH first and cty second; a heard zone or an empty exchange
 * is never touched. */
static void
test_missing_cq_zone (void)
{
  GError *err = NULL;
  LogflExchDef *rtty =
      logfl_exch_def_parse (preset_named ("CQ WW RTTY")->exch_def, &err);
  g_assert_no_error (err);
  LogflExchDef *iaru =
      logfl_exch_def_parse (preset_named ("IARU HF")->exch_def, &err);
  g_assert_no_error (err);
  LogflCty *cty = load_cty ();
  LogflQso *q = mk_qso ("K1AB", "20m", "RTTY", 1000);

  q->srx_string = g_strdup ("MA");
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, cty, q), ==, 5);
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, NULL, q), ==, 5);
  g_free (q->srx_string);
  q->srx_string = g_strdup ("05 MA");        /* heard: nothing to fill */
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, cty, q), ==, 0);
  g_free (q->srx_string);
  q->srx_string = g_strdup ("");             /* nothing heard: a gap */
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, cty, q), ==, 0);
  g_free (q->srx_string);
  q->srx_string = NULL;
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, cty, q), ==, 0);

  /* QC names no single zone: cty by prefix, and nothing without it. */
  g_free (q->call);
  q->call = g_strdup ("VE2XYZ");
  q->srx_string = g_strdup ("QC");
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, cty, q), ==, 5);
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, NULL, q), ==, 0);
  /* The state beats cty: cty says 5 for VE7 and W6 alike. */
  g_free (q->call);
  q->call = g_strdup ("VE7AB");
  g_free (q->srx_string);
  q->srx_string = g_strdup ("BC");
  g_assert_cmpint (logfl_exch_missing_cq_zone (rtty, cty, q), ==, 3);
  /* IARU's first field is the ITU zone / HQ text, not a CQ zone. */
  g_free (q->srx_string);
  q->srx_string = g_strdup ("MA");
  g_assert_cmpint (logfl_exch_missing_cq_zone (iaru, cty, q), ==, 0);

  logfl_qso_free (q);
  logfl_cty_free (cty);
  logfl_exch_def_free (iaru);
  logfl_exch_def_free (rtty);
}

static void
test_score_wpx (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "points=own-country=1;same-cont=1/2;other-cont=3/6;\n"
      "mult=prefix\nmult_scope=contest\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "OK1AAA", "20m", "CW", NULL);  /* 1 pt, OK1        */
  add_sqso (qsos, 2, "OK1BBB", "40m", "CW", NULL);  /* 1 pt (flat), dup
                                                       OK1 contest-wide */
  add_sqso (qsos, 3, "DL1CC", "40m", "CW", NULL);   /* 2 pts (low), DL1 */
  add_sqso (qsos, 4, "K2DD", "40m", "CW", NULL);    /* 6 pts (low), K2  */
  add_sqso (qsos, 5, "K2EE", "20m", "CW", NULL);    /* 3 pts, K2 dup    */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 13);
  g_assert_cmpint (tot.mults, ==, 3);
  g_assert_cmpint (tot.total, ==, 39);
  g_assert_null (score_of (scores, 2)->mult);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "K2");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

static void
test_score_euhfc (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\nfields=year;\ncounts=eu-only\n"
      "points=default=1;\nmult=exch\n"
      "[field:year]\nlabel=Year\ntype=text\n", &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "OK1AAA", "80m", "CW", "82");  /* 1 pt, mult 82    */
  add_sqso (qsos, 2, "OK2BBB", "80m", "CW", "82");  /* 1 pt, 82 known   */
  add_sqso (qsos, 3, "DL1CC", "40m", "CW", "82");   /* 1 pt, 82 new band */
  add_sqso (qsos, 4, "K1AB", "20m", "CW", "99");    /* non-EU: nothing  */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 3);
  g_assert_cmpint (tot.mults, ==, 2);
  g_assert_cmpint (tot.total, ==, 6);
  g_assert_cmpint (score_of (scores, 4)->points, ==, 0);
  g_assert_null (score_of (scores, 4)->mult);

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* SAC from an OK seat, scored with the preset itself: 1 point per
 * Scandinavian QSO, mults = prefix numbers per entity and band (§8.2). */
static void
test_score_sac (void)
{
  GError *err = NULL;
  const LogflContestPreset *p = preset_named ("SAC");
  g_assert_cmpstr (p->adif_id, ==, "SAC-CW");
  LogflExchDef *def = logfl_exch_def_parse (p->exch_def, &err);
  g_assert_no_error (err);
  g_assert_true (def->tx_serial);
  g_assert_cmpint (((LogflExchField *) def->fields->pdata[0])->type, ==,
                   LOGFL_EXCH_SERIAL);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "SM3ABC", "20m", "CW", NULL);    /* 1 pt, SM3         */
  add_sqso (qsos, 2, "SK3W", "20m", "CW", NULL);      /* 1 pt, SM3 known   */
  add_sqso (qsos, 3, "7S3A", "20m", "CW", NULL);      /* 1 pt, SM3 known   */
  add_sqso (qsos, 4, "LA/G3XYZ", "20m", "CW", NULL);  /* no number: LA0    */
  add_sqso (qsos, 5, "OZ150A", "20m", "CW", NULL);    /* first number: OZ1 */
  add_sqso (qsos, 6, "DL1AB", "20m", "CW", NULL);     /* not Scandinavian  */
  add_sqso (qsos, 7, "SM3ABC", "20m", "CW", NULL);    /* dupe              */
  add_sqso (qsos, 8, "SM3ABC", "40m", "CW", NULL);    /* SM3 new on 40 m   */
  add_sqso (qsos, 9, "OH0X", "20m", "CW", NULL);      /* Aland: OH0        */
  add_sqso (qsos, 10, "OH/DL1AB", "20m", "CW", NULL); /* Finland area 0 —
                                                         reads OH0 as well,
                                                         a mult of its own */
  add_sqso (qsos, 11, "OX3XR", "20m", "CW", NULL);    /* Greenland (NA)    */
  add_sqso (qsos, 12, "5P5X", "20m", "CW", NULL);     /* 5P is the prefix,
                                                         the number is 5   */
  add_sqso (qsos, 13, "SM3ABC/5", "20m", "CW", NULL); /* digit designator  */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 11);
  g_assert_cmpint (tot.mults, ==, 9);
  g_assert_cmpint (tot.total, ==, 99);

  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "SM3");
  g_assert_cmpint (score_of (scores, 2)->points, ==, 1);
  g_assert_null (score_of (scores, 2)->mult);
  g_assert_null (score_of (scores, 3)->mult);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "LA0");
  g_assert_cmpstr (score_of (scores, 5)->mult, ==, "OZ1");
  g_assert_cmpint (score_of (scores, 6)->points, ==, 0);
  g_assert_null (score_of (scores, 6)->mult);
  g_assert_cmpint (score_of (scores, 7)->points, ==, 0);
  g_assert_cmpstr (score_of (scores, 8)->mult, ==, "SM3");
  g_assert_cmpstr (score_of (scores, 9)->mult, ==, "OH0");
  g_assert_cmpstr (score_of (scores, 10)->mult, ==, "OH0");
  g_assert_cmpstr (score_of (scores, 11)->mult, ==, "OX3");
  g_assert_cmpstr (score_of (scores, 12)->mult, ==, "OZ5");
  g_assert_cmpstr (score_of (scores, 13)->mult, ==, "SM5");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

static void
test_score_wae (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\ntx_serial=true\nfields=nr;\ncounts=eu-dx\n"
      "points=default=1;\nmult=country-areas\n"
      "mult_weight=80m:4;40m:3;20m:2;15m:2;10m:2;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "K1AB", "80m", "CW", NULL);    /* 1 pt, K1 ×4      */
  add_sqso (qsos, 2, "K3CD/1", "80m", "CW", NULL);  /* 1 pt, K1 known   */
  add_sqso (qsos, 3, "JR4AAA", "40m", "CW", NULL);  /* 1 pt, JA4 ×3     */
  add_sqso (qsos, 4, "UA9ABC", "20m", "CW", NULL);  /* 1 pt, RA9 ×2     */
  add_sqso (qsos, 5, "DL1AB", "20m", "CW", NULL);   /* EU-EU: nothing   */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 4);
  g_assert_cmpint (tot.mults, ==, 9);
  g_assert_cmpint (tot.total, ==, 36);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "K1");
  g_assert_null (score_of (scores, 2)->mult);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "RA9");
  g_assert_cmpint (score_of (scores, 5)->points, ==, 0);

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* WAE RTTY (darc.de WAE rules §12): the scoring of the other parts with
 * the continental limit lifted. From an OK seat a European QSO — an OK one
 * too — is worth its point and brings its WAE country, next to the
 * non-European entities and call areas; every band weighs as in §6. */
static void
test_score_waertty (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      preset_named ("WAE DX RTTY")->exch_def, &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "DL1AB", "80m", "RTTY", "001");  /* EU-EU: DL ×4     */
  add_sqso (qsos, 2, "OK2ABC", "80m", "RTTY", "002"); /* own country: OK ×4 */
  add_sqso (qsos, 3, "DK3CD", "80m", "RTTY", "003");  /* DL known         */
  add_sqso (qsos, 4, "K1AB", "40m", "RTTY", "004");   /* non-EU: K1 ×3    */
  add_sqso (qsos, 5, "DL1AB", "40m", "RTTY", "005");  /* DL, new band ×3  */
  add_sqso (qsos, 6, "JR4AAA", "20m", "RTTY", "006"); /* JA4 ×2           */
  add_sqso (qsos, 7, "UA9ABC", "20m", "RTTY", "007"); /* RA9 ×2           */
  add_sqso (qsos, 8, "IT9ABC", "15m", "RTTY", "008"); /* WAE list: IT9 ×2 */
  add_sqso (qsos, 9, "I2ABC", "15m", "RTTY", "009");  /* Italy apart: I ×2 */
  add_sqso (qsos, 10, "OH1AB", "10m", "RTTY", "010"); /* OH ×2            */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 10);
  /* 80 m: DL OK = 2×4; 40 m: K1 DL = 2×3; 20 m: JA4 RA9 = 2×2;
   * 15 m: IT9 I = 2×2; 10 m: OH = 1×2. */
  g_assert_cmpint (tot.mults, ==, 24);
  g_assert_cmpint (tot.total, ==, 240);
  g_assert_cmpint (score_of (scores, 1)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "DL");
  g_assert_cmpint (score_of (scores, 2)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 2)->mult, ==, "OK");
  g_assert_cmpint (score_of (scores, 3)->points, ==, 1);
  g_assert_null (score_of (scores, 3)->mult);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "K1");
  g_assert_cmpstr (score_of (scores, 5)->mult, ==, "DL");
  g_assert_cmpstr (score_of (scores, 6)->mult, ==, "JA4");
  g_assert_cmpstr (score_of (scores, 7)->mult, ==, "RA9");
  g_assert_cmpstr (score_of (scores, 8)->mult, ==, "IT9");
  g_assert_cmpstr (score_of (scores, 9)->mult, ==, "I");
  g_assert_cmpstr (score_of (scores, 10)->mult, ==, "OH");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

static void
test_score_iaru (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\nfields=exch;\n"
      "points=exch-text=1;same-zone=1;same-cont=3;other-cont=5;\n"
      "mult=zone+exch-text\n"
      "[field:exch]\nlabel=Zone/HQ\ntype=auto\nadif_num=ITUZ\n", &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "OM3AA", "20m", "CW", "28");   /* same zone: 1     */
  add_sqso (qsos, 2, "DL1AB", "20m", "CW", "27");   /* EU, diff zone: 3 */
  add_sqso (qsos, 3, "K1AB", "20m", "CW", "8");     /* other cont: 5    */
  add_sqso (qsos, 4, "DA0HQ", "20m", "SSB", "DARC");/* HQ text: 1       */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (tot.points, ==, 10);
  g_assert_cmpint (tot.mults, ==, 4);    /* zones 28 27 8 + DARC */
  g_assert_cmpint (tot.total, ==, 40);
  g_assert_cmpint (score_of (scores, 4)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "DARC");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* LZ DX (lzdx.bfra.bg/rulesen.html, read 2026-11-12), from an OK seat:
 * 10 points for an LZ station, 3 other continent, 1 same continent with
 * the own country in it; mults = ITU zones + LZ districts per band,
 * whatever the mode — while the QSO itself counts once on CW and once on
 * SSB. */
static void
test_score_lzdx (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      preset_named ("LZ DX")->exch_def, &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "LZ1ABC", "20m", "CW", "SF");   /* 10, zone 28 + SF    */
  add_sqso (qsos, 2, "LZ1ABC", "20m", "SSB", "SF");  /* 10 again on SSB —
                                                        the mults are per
                                                        band, not mode     */
  add_sqso (qsos, 3, "DL1AB", "20m", "CW", "28");    /* 1, zone 28 known   */
  add_sqso (qsos, 4, "OK2XYZ", "20m", "CW", "28");   /* own country: 1     */
  add_sqso (qsos, 5, "K1AB", "20m", "CW", "8");      /* 3, zone 8          */
  add_sqso (qsos, 6, "LZ2XY", "20m", "CW", "PD");    /* 10, PD             */
  add_sqso (qsos, 7, "LZ5ZZ", "20m", "CW", "SF");    /* 10, SF known       */
  add_sqso (qsos, 8, "LZ1ABC", "40m", "CW", "SF");   /* 10, 28 + SF again —
                                                        per band           */
  add_sqso (qsos, 9, "DL1AB", "40m", "CW", "VN");    /* 1; text behind a DL
                                                        call is no district */
  add_sqso (qsos, 10, "LZ1ABC", "20m", "CW", "SF");  /* dupe: 0, none      */
  add_sqso (qsos, 11, "JA1ABC", "15m", "SSB", "45"); /* 3, zone 45         */
  add_sqso (qsos, 12, "DL1AB", "15m", "CW", "28");   /* 1, zone 28         */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_true (tot.have_points);
  g_assert_true (tot.have_mult);
  g_assert_cmpint (tot.points, ==, 60);
  /* 20 m: 28 SF 8 PD; 40 m: 28 SF; 15 m: 45 28. */
  g_assert_cmpint (tot.mults, ==, 8);
  g_assert_cmpint (tot.total, ==, 480);

  g_assert_cmpint (score_of (scores, 1)->points, ==, 10);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "28 SF");
  g_assert_cmpint (score_of (scores, 2)->points, ==, 10);
  g_assert_null (score_of (scores, 2)->mult);
  g_assert_cmpint (score_of (scores, 3)->points, ==, 1);
  g_assert_null (score_of (scores, 3)->mult);
  g_assert_cmpint (score_of (scores, 4)->points, ==, 1);
  g_assert_null (score_of (scores, 4)->mult);
  g_assert_cmpint (score_of (scores, 5)->points, ==, 3);
  g_assert_cmpstr (score_of (scores, 5)->mult, ==, "8");
  g_assert_cmpstr (score_of (scores, 6)->mult, ==, "PD");
  g_assert_cmpint (score_of (scores, 7)->points, ==, 10);
  g_assert_null (score_of (scores, 7)->mult);
  g_assert_cmpstr (score_of (scores, 8)->mult, ==, "28 SF");
  g_assert_cmpint (score_of (scores, 9)->points, ==, 1);
  g_assert_null (score_of (scores, 9)->mult);
  g_assert_cmpint (score_of (scores, 10)->points, ==, 0);
  g_assert_null (score_of (scores, 10)->mult);
  g_assert_cmpint (score_of (scores, 11)->points, ==, 3);
  g_assert_cmpstr (score_of (scores, 11)->mult, ==, "45");
  g_assert_cmpstr (score_of (scores, 12)->mult, ==, "28");

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* ARRL 10 m (rules v2.0 for 2026, arrl.org/10-meter, read 2026-11-15),
 * from an OK seat: CW 4 points, phone 2; states, provinces and Mexican
 * states + DXCC entities, each once on CW and once on phone. A W, VE or
 * XE station brings its state alone, Alaska and Hawaii are states, and
 * DXCC means Sicily is Italy. */
static void
test_score_arrl10 (void)
{
  GError *err = NULL;
  LogflExchDef *def = logfl_exch_def_parse (
      preset_named ("ARRL 10 m")->exch_def, &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "K1ABC", "10m", "CW", "CT");    /* 4, CT               */
  add_sqso (qsos, 2, "K1ABC", "10m", "SSB", "CT");   /* 2, CT once more: on
                                                        phone               */
  add_sqso (qsos, 3, "W3XYZ", "10m", "CW", "CT");    /* 4; CT known on CW,
                                                        and no entity K     */
  add_sqso (qsos, 4, "KL7AA", "10m", "CW", "AK");    /* 4, AK — a state, no
                                                        entity KL           */
  add_sqso (qsos, 5, "KH6XX", "10m", "SSB", "HI");   /* 2, HI               */
  add_sqso (qsos, 6, "VE3ABC", "10m", "CW", "ON");   /* 4, ON               */
  add_sqso (qsos, 7, "XE1AA", "10m", "SSB", "CMX");  /* 2, CMX              */
  add_sqso (qsos, 8, "DL1AB", "10m", "CW", "123");   /* 4, DL               */
  add_sqso (qsos, 9, "DL1AB", "10m", "SSB", "45");   /* 2, DL on phone      */
  add_sqso (qsos, 10, "DL2XY", "10m", "CW", NULL);   /* 4, DL known         */
  add_sqso (qsos, 11, "I1ABC", "10m", "CW", "12");   /* 4, I                */
  add_sqso (qsos, 12, "IT9ABC", "10m", "CW", "13");  /* 4; Sicily is Italy  */
  add_sqso (qsos, 13, "KP4AA", "10m", "CW", "55");   /* 4, KP4: a possession
                                                        is DX               */
  add_sqso (qsos, 14, "K1ABC", "10m", "CW", "CT");   /* dupe: 0, none       */
  add_sqso (qsos, 15, "K5ZZ", "10m", "FM", "TX");    /* 2 — FM is phone; TX */
  add_sqso (qsos, 16, "W5AB", "10m", "SSB", "TX");   /* 2; TX known on phone */
  add_sqso (qsos, 17, "OK2XYZ", "10m", "CW", "88");  /* 4, the own country
                                                        counts: OK          */
  add_sqso (qsos, 18, "DL3ZZ", "10m", "SSB", "CT");  /* 2; text behind a DL
                                                        call is no state    */
  add_sqso (qsos, 19, "OK1XX/MM", "10m", "CW", "1"); /* 4; its ITU region is
                                                        not modeled         */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_true (tot.have_points);
  g_assert_true (tot.have_mult);
  /* 11 on CW × 4 + 7 on phone × 2. */
  g_assert_cmpint (tot.points, ==, 58);
  /* CW: CT AK ON DL I KP4 OK; phone: CT HI CMX DL TX. */
  g_assert_cmpint (tot.mults, ==, 12);
  g_assert_cmpint (tot.total, ==, 696);

  g_assert_cmpint (score_of (scores, 1)->points, ==, 4);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "CT");
  g_assert_cmpint (score_of (scores, 2)->points, ==, 2);
  g_assert_cmpstr (score_of (scores, 2)->mult, ==, "CT");
  g_assert_cmpint (score_of (scores, 3)->points, ==, 4);
  g_assert_null (score_of (scores, 3)->mult);
  g_assert_cmpstr (score_of (scores, 4)->mult, ==, "AK");
  g_assert_cmpint (score_of (scores, 5)->points, ==, 2);
  g_assert_cmpstr (score_of (scores, 5)->mult, ==, "HI");
  g_assert_cmpstr (score_of (scores, 6)->mult, ==, "ON");
  g_assert_cmpstr (score_of (scores, 7)->mult, ==, "CMX");
  g_assert_cmpstr (score_of (scores, 8)->mult, ==, "DL");
  g_assert_cmpstr (score_of (scores, 9)->mult, ==, "DL");
  g_assert_cmpint (score_of (scores, 10)->points, ==, 4);
  g_assert_null (score_of (scores, 10)->mult);
  g_assert_cmpstr (score_of (scores, 11)->mult, ==, "I");
  g_assert_cmpint (score_of (scores, 12)->points, ==, 4);
  g_assert_null (score_of (scores, 12)->mult);
  g_assert_cmpstr (score_of (scores, 13)->mult, ==, "KP4");
  g_assert_cmpint (score_of (scores, 14)->points, ==, 0);
  g_assert_null (score_of (scores, 14)->mult);
  g_assert_cmpint (score_of (scores, 15)->points, ==, 2);
  g_assert_cmpstr (score_of (scores, 15)->mult, ==, "TX");
  g_assert_cmpint (score_of (scores, 16)->points, ==, 2);
  g_assert_null (score_of (scores, 16)->mult);
  g_assert_cmpint (score_of (scores, 17)->points, ==, 4);
  g_assert_cmpstr (score_of (scores, 17)->mult, ==, "OK");
  g_assert_cmpint (score_of (scores, 18)->points, ==, 2);
  g_assert_null (score_of (scores, 18)->mult);
  g_assert_cmpint (score_of (scores, 19)->points, ==, 4);
  g_assert_null (score_of (scores, 19)->mult);

  g_hash_table_unref (scores);
  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* The distance behind the FT Challenge points, against figures that owe
 * nothing to the formula under test: along a meridian one degree of
 * latitude is 6371 km × π / 180 = 111.195 km. */
static void
test_grid_distance (void)
{
  /* JO70 and JO71: the centres lie at 50.5° N and 51.5° N on 15° E. */
  g_assert_cmpfloat_with_epsilon (logfl_grid_distance_km ("JO70", "JO71"),
                                  111.195, 0.001);
  /* Nearly pole to pole along 1° E: 179 degrees. */
  g_assert_cmpfloat_with_epsilon (logfl_grid_distance_km ("JA00", "JR09"),
                                  179 * 111.19493, 0.01);
  /* Short path: AJ00 and RJ90 face each other across the date line, 2° of
   * longitude apart just off the equator — not 358° the long way round. */
  double km = logfl_grid_distance_km ("AJ00", "RJ90");
  g_assert_cmpfloat (km, >, 222.3);
  g_assert_cmpfloat (km, <, 222.5);
  /* The same square; any case; a longer locator counts by its square. */
  g_assert_cmpfloat_with_epsilon (logfl_grid_distance_km ("JO70", "JO70"),
                                  0.0, 1e-9);
  g_assert_cmpfloat_with_epsilon (logfl_grid_distance_km ("jo71", "JO70FC"),
                                  111.195, 0.001);
  /* No locator on a side, no distance — the sponsors' ZZ00 among them. */
  static const char *const none[] = { NULL, "", "JO7", "J070", "ZZ00",
                                      "SO70", "JO7X" };
  for (gsize i = 0; i < G_N_ELEMENTS (none); i++)
    {
      g_assert_cmpfloat (logfl_grid_distance_km (none[i], "JO70"), <, 0);
      g_assert_cmpfloat (logfl_grid_distance_km ("JO70", none[i]), <, 0);
    }
}

/* An FT program's QSO in a contest worked with the standard messages: only
 * a definition whose exchange is the grid takes it, and the two grids of
 * the packet become the exchange. */
static void
test_exch_ft (void)
{
  GError *err = NULL;
  guint n = 0;
  const LogflContestPreset *p = logfl_contest_presets (&n);
  for (guint i = 0; i < n; i++)
    {
      gboolean ftc = g_str_equal (p[i].name, "FT Challenge");
      LogflExchDef *d = logfl_exch_def_parse (p[i].exch_def, &err);
      g_assert_no_error (err);
      g_assert_cmpint (logfl_exch_def_takes_ft (d), ==, ftc);
      /* … and it alone counts a station once per band, whatever the mode. */
      g_assert_cmpstr (logfl_exch_def_dup_mode (d, "FT4"), ==,
                       ftc ? NULL : "FT4");
      logfl_exch_def_free (d);
    }
  g_assert_false (logfl_exch_def_takes_ft (NULL));
  g_assert_cmpstr (logfl_exch_def_dup_mode (NULL, "CW"), ==, "CW");

  LogflExchDef *def = logfl_exch_def_parse (
      preset_named ("FT Challenge")->exch_def, &err);
  g_assert_no_error (err);

  /* Both grids in the packet, ours longer than the four characters that
   * went out; GRIDSQUARE stays as handed over. */
  LogflQso *q = mk_qso ("G7BTP", "20m", "FT4", 1000);
  q->gridsquare = g_strdup ("io93");
  q->my_gridsquare = g_strdup ("JO70fc");
  q->srx_string = g_strdup ("stale");
  logfl_exch_apply_ft (def, "JO60", q);
  g_assert_cmpstr (q->stx_string, ==, "JO70");
  g_assert_cmpstr (q->srx_string, ==, "IO93");
  g_assert_cmpstr (q->gridsquare, ==, "io93");
  g_assert_null (q->extras);
  logfl_qso_free (q);

  /* The station answered with the report: no grid, nothing received — and
   * our own grid from the contest when the packet names none. */
  q = mk_qso ("DL1ABC", "20m", "FT8", 1001);
  logfl_exch_apply_ft (def, " jo70 ", q);
  g_assert_cmpstr (q->stx_string, ==, "JO70");
  g_assert_null (q->srx_string);
  logfl_qso_free (q);
  q = mk_qso ("DL1ABC", "20m", "FT8", 1002);
  logfl_exch_apply_ft (def, NULL, q);
  g_assert_null (q->stx_string);
  g_assert_null (q->srx_string);
  logfl_qso_free (q);

  /* Typed into the entry row, the grid lands in GRIDSQUARE and in the
   * exchange, with no tag in extras; an edit of the exchange takes the
   * column along, and an emptied exchange empties it. */
  q = logfl_qso_new ();
  const char *typed[] = { "jn00" };
  logfl_exch_apply (def, typed, 1, "jo70", 0, q);
  g_assert_cmpstr (q->gridsquare, ==, "JN00");
  g_assert_cmpstr (q->srx_string, ==, "JN00");
  g_assert_cmpstr (q->stx_string, ==, "JO70");
  g_assert_null (q->extras);
  edit_rcvd (def, q, "JN01");
  g_assert_cmpstr (q->gridsquare, ==, "JN01");
  g_assert_null (q->extras);
  edit_rcvd (def, q, NULL);
  g_assert_null (q->gridsquare);
  g_assert_null (q->extras);
  logfl_qso_free (q);
  logfl_exch_def_free (def);
}

/* The store's contest dup question without a mode: the call on the band,
 * whatever it was worked in — and still this contest alone. */
static void
test_dup_any_mode (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  LogflContest *c = mk_contest (s, "FT Challenge 2026", NULL,
                                preset_named ("FT Challenge")->exch_def);
  add_cqso (s, c->id, "G7BTP", "20m", "FT8", 1700000000, 0);
  add_cqso (s, 0, "DL1ABC", "20m", "FT8", 1700000060, 0);   /* main log */

  gboolean dup = TRUE;
  g_assert_true (logfl_store_contest_dup_check (s, c->id, "G7BTP", "20m",
                                                "FT4", &dup, &err));
  g_assert_false (dup);
  g_assert_true (logfl_store_contest_dup_check (s, c->id, "g7btp", "20M",
                                                NULL, &dup, &err));
  g_assert_true (dup);
  g_assert_true (logfl_store_contest_dup_check (s, c->id, "G7BTP", "20m",
                                                "", &dup, &err));
  g_assert_true (dup);
  g_assert_true (logfl_store_contest_dup_check (s, c->id, "G7BTP", "15m",
                                                NULL, &dup, &err));
  g_assert_false (dup);
  g_assert_true (logfl_store_contest_dup_check (s, c->id, "DL1ABC", "20m",
                                                NULL, &dup, &err));
  g_assert_false (dup);
  g_assert_no_error (err);

  logfl_contest_free (c);
  logfl_store_close (s);
}

/* An FT Challenge QSO as the UDP link leaves it: our grid sent, theirs
 * received — NULL for a station that never sent one. */
static void
add_ftqso (GPtrArray *a, gint64 id, const char *call, const char *band,
           const char *mode, const char *rcvd)
{
  add_sqso (a, id, call, band, mode, rcvd);
  ((LogflQso *) a->pdata[0])->stx_string = g_strdup ("JO70");
}

/* FT Challenge from JO70 (centre 50.5° N, 15° E). The distances in the
 * comments are great-circle km to the centre of the square received. */
static void
test_score_ftc (void)
{
  GError *err = NULL;
  const LogflContestPreset *preset = preset_named ("FT Challenge");
  LogflExchDef *def = logfl_exch_def_parse (preset->exch_def, &err);
  g_assert_no_error (err);

  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_ftqso (qsos, 1, "G7BTP", "20m", "FT8", "IO93");   /* 1142: 1, IO       */
  add_ftqso (qsos, 2, "TF3ABC", "20m", "FT8", "HP94");  /* 2598: 1, HP       */
  add_ftqso (qsos, 3, "UA9ABC", "20m", "FT4", "MO05");  /* 3069: 2, MO       */
  add_ftqso (qsos, 4, "EA8ABC", "20m", "FT8", "IL18");  /* 3627: 2, IL       */
  add_ftqso (qsos, 5, "K1ABC", "20m", "FT8", "FN42");   /* 6267: 3, FN       */
  add_ftqso (qsos, 6, "K6ABC", "20m", "FT4", "CM97");   /* 9326: 4, CM       */
  add_ftqso (qsos, 7, "DL1ABC", "20m", "FT8", NULL);    /* no grid: 1, none  */
  add_ftqso (qsos, 8, "DL2ABC", "20m", "FT8", "ZZ00");  /* ZZ00: 1, none     */
  add_ftqso (qsos, 9, "G7BTP", "20m", "FT4", "IO93");   /* FT4 after FT8 on
                                                           the band: dupe    */
  add_ftqso (qsos, 10, "G7BTP", "15m", "FT4", "IO93");  /* 1, IO again: on
                                                           15 m              */
  add_ftqso (qsos, 11, "G8XYZ", "20m", "FT8", "IO91");  /* 1; IO known on
                                                           20 m              */
  add_ftqso (qsos, 12, "OK2XYZ", "20m", "FT8", "JO70"); /* our own square:
                                                           0 km, 1, JO       */
  /* No grid in the sent exchange: the station's own stands in, by its
   * square. */
  add_sqso (qsos, 13, "VK2ABC", "15m", "FT8", "QF56");  /* 15995: 6, QF      */
  ((LogflQso *) qsos->pdata[0])->my_gridsquare = g_strdup ("JO70FC");
  add_ftqso (qsos, 14, "F5ABC", "15m", "FT8", "jn00ab"); /* 1553: 1, JN — as
                                                            typed            */
  LogflContestTotals tot;
  GHashTable *scores =
    logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_true (tot.have_points);
  g_assert_true (tot.have_mult);
  g_assert_cmpint (tot.points, ==, 25);
  /* 20 m: IO HP MO IL FN CM JO; 15 m: IO QF JN. */
  g_assert_cmpint (tot.mults, ==, 10);
  g_assert_cmpint (tot.total, ==, 250);

  g_assert_cmpint (score_of (scores, 1)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 1)->mult, ==, "IO");
  g_assert_cmpint (score_of (scores, 2)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 2)->mult, ==, "HP");
  g_assert_cmpint (score_of (scores, 3)->points, ==, 2);
  g_assert_cmpstr (score_of (scores, 3)->mult, ==, "MO");
  g_assert_cmpint (score_of (scores, 4)->points, ==, 2);
  g_assert_cmpint (score_of (scores, 5)->points, ==, 3);
  g_assert_cmpstr (score_of (scores, 5)->mult, ==, "FN");
  g_assert_cmpint (score_of (scores, 6)->points, ==, 4);
  g_assert_cmpint (score_of (scores, 7)->points, ==, 1);
  g_assert_null (score_of (scores, 7)->mult);
  g_assert_cmpint (score_of (scores, 8)->points, ==, 1);
  g_assert_null (score_of (scores, 8)->mult);
  g_assert_cmpint (score_of (scores, 9)->points, ==, 0);
  g_assert_null (score_of (scores, 9)->mult);
  g_assert_cmpint (score_of (scores, 10)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 10)->mult, ==, "IO");
  g_assert_cmpint (score_of (scores, 11)->points, ==, 1);
  g_assert_null (score_of (scores, 11)->mult);
  g_assert_cmpint (score_of (scores, 12)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 12)->mult, ==, "JO");
  g_assert_cmpint (score_of (scores, 13)->points, ==, 6);
  g_assert_cmpstr (score_of (scores, 13)->mult, ==, "QF");
  g_assert_cmpint (score_of (scores, 14)->points, ==, 1);
  g_assert_cmpstr (score_of (scores, 14)->mult, ==, "JN");
  g_hash_table_unref (scores);
  logfl_exch_def_free (def);

  /* The same log under the app's own dup rule: the FT4 QSO with G7BTP is
   * a second QSO there, and scores its point. */
  GString *text = g_string_new (preset->exch_def);
  g_assert_cmpuint (g_string_replace (text, "dup=band\n", "dup=band-mode\n",
                                      0), ==, 1);
  def = logfl_exch_def_parse (text->str, &err);
  g_assert_no_error (err);
  g_string_free (text, TRUE);
  g_assert_false (def->dup_any_mode);
  scores = logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
  g_assert_nonnull (scores);
  g_assert_cmpint (score_of (scores, 9)->points, ==, 1);
  g_assert_cmpint (tot.points, ==, 26);
  g_assert_cmpint (tot.mults, ==, 10);
  g_hash_table_unref (scores);

  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
  logfl_exch_def_free (def);
}

/* The four scopes a multiplier can be new in, over one and the same log:
 * five German stations on 20 m CW, 20 m SSB, 15 m CW, 20 m CW again and
 * 20 m FM — phone like SSB. */
static void
test_score_mult_scope (void)
{
  static const struct { const char *scope; int mults; } cases[] = {
    { "band", 2 },             /* 20 m, 15 m                    */
    { "contest", 1 },
    { "band-mode", 3 },        /* 20 m CW, 20 m phone, 15 m CW  */
    { "mode", 2 },             /* CW, phone                     */
  };
  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "DL1AB", "20m", "CW", NULL);
  add_sqso (qsos, 2, "DL2XY", "20m", "SSB", NULL);
  add_sqso (qsos, 3, "DL3ZZ", "15m", "CW", NULL);
  add_sqso (qsos, 4, "DL4QQ", "20m", "CW", NULL);
  add_sqso (qsos, 5, "DL5PP", "20m", "FM", NULL);

  for (gsize i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GError *err = NULL;
      char *text = g_strdup_printf (
          "[exchange]\nfields=nr;\npoints=default=1;\n"
          "mult=dxcc\nmult_scope=%s\n[field:nr]\ntype=serial\n",
          cases[i].scope);
      LogflExchDef *def = logfl_exch_def_parse (text, &err);
      g_assert_no_error (err);
      LogflContestTotals tot;
      GHashTable *scores =
        logfl_contest_score (def, cty, "OK1BR", qsos, &tot);
      g_assert_nonnull (scores);
      g_assert_cmpint (tot.points, ==, 5);
      g_assert_cmpint (tot.mults, ==, cases[i].mults);
      g_hash_table_unref (scores);
      logfl_exch_def_free (def);
      g_free (text);
    }

  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
}

/* #35: the entry row offers the zone cty knows for a call — but not where
 * the station answers with text in that very field. In LZ DX "28" behind
 * LZ1ABC would sit where the district is due. */
static void
test_expects_text (void)
{
  GError *err = NULL;
  LogflCtyInfo lz = cty_of ("Bulgaria", "LZ", "EU");
  LogflCtyInfo dl = cty_of ("Fed. Rep. of Germany", "DL", "EU");
  LogflCtyInfo k  = cty_of ("United States", "K", "NA");
  LogflCtyInfo yo = cty_of ("Romania", "YO", "EU");
  LogflCtyInfo none = { 0 };

  /* LZ DX: one field for the zone or the district — text from LZ. */
  LogflExchDef *d =
      logfl_exch_def_parse (preset_named ("LZ DX")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_true (logfl_exch_expects_text (d, 0, &lz));
  g_assert_false (logfl_exch_expects_text (d, 0, &dl));
  g_assert_false (logfl_exch_expects_text (d, 0, &none));
  g_assert_false (logfl_exch_expects_text (d, 0, NULL));
  g_assert_false (logfl_exch_expects_text (d, 1, &lz));  /* no such field */
  logfl_exch_def_free (d);
  g_assert_false (logfl_exch_expects_text (NULL, 0, &lz));

  /* IARU HF: the same field, but the rule names no entity — a call does
   * not tell an HQ station, so every call keeps its zone. */
  d = logfl_exch_def_parse (preset_named ("IARU HF")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_false (logfl_exch_expects_text (d, 0, &dl));
  g_assert_false (logfl_exch_expects_text (d, 0, &lz));
  logfl_exch_def_free (d);

  /* CQ WW RTTY: K and VE are named, yet their text has the field behind
   * the zone — the zone field, a NUMBER, still gets its zone. */
  d = logfl_exch_def_parse (preset_named ("CQ WW RTTY")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_false (logfl_exch_expects_text (d, 0, &k));
  g_assert_false (logfl_exch_expects_text (d, 1, &k));
  logfl_exch_def_free (d);

  /* YO DX: exch:YO on a field that takes both — a YO station sends its
   * county where everybody else sends a serial. */
  d = logfl_exch_def_parse (preset_named ("YO DX")->exch_def, &err);
  g_assert_no_error (err);
  g_assert_true (logfl_exch_expects_text (d, 0, &yo));
  g_assert_false (logfl_exch_expects_text (d, 0, &dl));
  logfl_exch_def_free (d);
}

static void
test_score_unavailable (void)
{
  GError *err = NULL;
  LogflCty *cty = load_cty ();
  GPtrArray *qsos = g_ptr_array_new_with_free_func (
      (GDestroyNotify) logfl_qso_free);
  add_sqso (qsos, 1, "DL1AB", "20m", "CW", NULL);
  LogflContestTotals tot;

  /* No scoring rule → no score, never zeros pretending to be one. */
  LogflExchDef *plain = logfl_exch_def_parse (
      "[exchange]\nfields=nr;\n[field:nr]\nlabel=Nr\ntype=serial\n", &err);
  g_assert_no_error (err);
  g_assert_null (logfl_contest_score (plain, cty, "OK1BR", qsos, &tot));
  g_assert_false (tot.have_points);
  logfl_exch_def_free (plain);

  /* An unresolvable own seat cannot judge relations → also no score. */
  LogflExchDef *def = logfl_exch_def_parse (
      "[exchange]\nfields=nr;\npoints=own-country=1;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\n", &err);
  g_assert_no_error (err);
  g_assert_null (logfl_contest_score (def, cty, NULL, qsos, &tot));
  g_assert_null (logfl_contest_score (def, cty, "1234", qsos, &tot));
  g_assert_null (logfl_contest_score (def, NULL, "OK1BR", qsos, &tot));
  logfl_exch_def_free (def);

  g_ptr_array_unref (qsos);
  logfl_cty_free (cty);
}

/* #27: the part of a contest run in parts follows the QSO's mode — ADIF
 * has no bare CQ-WW, and cqww.com's robot takes CQ-WW-CW / -SSB only. */
static void
test_contest_id_for_mode (void)
{
  static const struct { const char *id, *mode, *want; } cases[] = {
    { "CQ-WW", "SSB", "CQ-WW-SSB" },
    { "CQ-WW", "CW", "CQ-WW-CW" },
    { "CQ-WW", "FM", "CQ-WW-SSB" },        /* phone is one part */
    { "CQ-WW", "AM", "CQ-WW-SSB" },
    { "CQ-WW", "ssb", "CQ-WW-SSB" },
    { "CQ-WW", "FT8", "CQ-WW" },           /* no such part: as stored */
    { "CQ-WW", "RTTY", "CQ-WW" },          /* CQ WW RTTY is another contest */
    { "CQ-WW", NULL, "CQ-WW" },
    { "CQ-WW", "", "CQ-WW" },
    { "CQ-WW-CW", "SSB", "CQ-WW-SSB" },    /* a stored part gives way */
    { "CQ-WW-RTTY", "RTTY", "CQ-WW-RTTY" },
    { "CQ-WW-RTTY", "SSB", "CQ-WW-RTTY" }, /* shares the prefix, stays */
    { "CQ-WPX", "CW", "CQ-WPX-CW" },
    { "CQ-WPX-RTTY", "CW", "CQ-WPX-RTTY" },
    { "SAC-CW", "SSB", "SAC-SSB" },        /* the October part */
    { "SAC-CW", "CW", "SAC-CW" },
    { "SAC-CW", "FT8", "SAC-CW" },
    { "SAC", "SSB", "SAC-SSB" },
    { "DARC-WAEDC-CW", "RTTY", "DARC-WAEDC-RTTY" },
    { "DARC-WAEDC-CW", "SSB", "DARC-WAEDC-SSB" },
    { "DARC-WAEDC-RTTY", "RTTY", "DARC-WAEDC-RTTY" }, /* the RTTY preset */
    { "CVA-DX-CW", "SSB", "CVA-DX-SSB" },
    { "EU-HF", "SSB", "EU-HF" },
    { "SARTG-RTTY", "RTTY", "SARTG-RTTY" },
    { "YOHFDX", "CW", "YOHFDX" },
    { "LZ DX", "SSB", "LZ DX" },           /* one id for CW and SSB */
    { "ARRL-10", "CW", "ARRL-10" },        /* one contest in both modes */
    { "ARRL-10", "SSB", "ARRL-10" },
    { "CQ-WWX", "SSB", "CQ-WWX" },         /* a prefix is not the family */
    { "", "SSB", "" },
  };
  for (gsize i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      char *got = logfl_contest_id_for_mode (cases[i].id, cases[i].mode);
      g_assert_cmpstr (got, ==, cases[i].want);
      g_free (got);
    }
  g_assert_null (logfl_contest_id_for_mode (NULL, "SSB"));

  /* Every preset id goes out as an id ADIF 3.1.7 lists (adif.org
   * Contest_ID enumeration, read 2026-10-24; LZ DX — the one id with a
   * space — on 2026-11-12; ARRL-10 in ADIF 3.1.8 on 2026-11-15) —
   * directly, or for a contest run in parts through each part the
   * resolver hands it. */
  static const char *const adif_ids[] = {
    "CQ-WW-CW", "CQ-WW-SSB", "CQ-WW-RTTY", "CQ-WPX-CW", "CQ-WPX-SSB",
    "CQ-WPX-RTTY", "SAC-CW", "SAC-SSB", "DARC-WAEDC-CW", "DARC-WAEDC-SSB",
    "DARC-WAEDC-RTTY", "CVA-DX-CW", "CVA-DX-SSB", "EU-HF", "IARU-HF",
    "OK-OM-DX", "SARTG-RTTY", "YOHFDX", "LZ DX", "ARRL-10", NULL,
  };
  static const char *const modes[] = { "CW", "SSB", "RTTY" };
  guint n = 0;
  const LogflContestPreset *p = logfl_contest_presets (&n);
  for (guint i = 0; i < n; i++)
    {
      if (!p[i].adif_id)
        continue;                /* Custom; FT Challenge — ADIF lists no
                                    id for it, and the preset prefills
                                    none */
      gboolean parted = FALSE;
      for (gsize m = 0; m < G_N_ELEMENTS (modes); m++)
        {
          char *got = logfl_contest_id_for_mode (p[i].adif_id, modes[m]);
          if (g_strcmp0 (got, p[i].adif_id) != 0)
            {
              parted = TRUE;
              g_assert_true (g_strv_contains (adif_ids, got));
            }
          g_free (got);
        }
      if (!parted)
        g_assert_true (g_strv_contains (adif_ids, p[i].adif_id));
    }
}

/* The record of one call in an ADIF export, up to its <EOR>. */
static char *
adif_record_of (const char *data, const char *call_tag)
{
  const char *at = strstr (data, call_tag);
  g_assert_nonnull (at);
  const char *end = strstr (at, "<EOR>");
  g_assert_nonnull (end);
  return g_strndup (at, (gsize) (end - at));
}

/* #27 on the ADIF side: CONTEST_ID carries the part the QSO's mode says.
 * A CQ WW contest stores the bare CQ-WW; its SSB weekend goes out as
 * CQ-WW-SSB, FM with it, a stray FT8 as stored. A SAC contest stored as
 * SAC-CW hands its SSB QSOs SAC-SSB. */
static void
test_adif_export_contest_id_by_mode (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  guint np = 0;
  const LogflContestPreset *p = logfl_contest_presets (&np);
  g_assert_cmpstr (p[0].adif_id, ==, "CQ-WW");
  LogflContest *ww = mk_contest (s, "CQ WW SSB 2026", p[0].adif_id,
                                 p[0].exch_def);
  add_cqso (s, ww->id, "K1LZ", "20m", "SSB", 1761300000, 0);
  add_cqso (s, ww->id, "JA1XYZ", "15m", "CW", 1761300100, 0);
  add_cqso (s, ww->id, "DL1ABC", "10m", "FM", 1761300200, 0);
  add_cqso (s, ww->id, "F5XYZ", "20m", "FT8", 1761300300, 0);
  LogflContest *sac = mk_contest (s, "SAC SSB 2026", "SAC-CW",
      "[exchange]\ntx_serial=true\nfields=nr;\n"
      "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n");
  add_cqso (s, sac->id, "SM5XYZ", "40m", "SSB", 1761300400, 1);

  guint n = 0;
  LogflStoreQuery all = { .contest = LOGFL_QUERY_CONTEST_ALL };
  char *data = logfl_adif_export_data (s, &all, &n, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (n, ==, 5);

  static const struct { const char *call_tag, *want; } recs[] = {
    { "<CALL:4>K1LZ",   "<CONTEST_ID:9>CQ-WW-SSB" },
    { "<CALL:6>JA1XYZ", "<CONTEST_ID:8>CQ-WW-CW" },
    { "<CALL:6>DL1ABC", "<CONTEST_ID:9>CQ-WW-SSB" },
    { "<CALL:5>F5XYZ",  "<CONTEST_ID:5>CQ-WW" },
    { "<CALL:6>SM5XYZ", "<CONTEST_ID:7>SAC-SSB" },
  };
  for (gsize i = 0; i < G_N_ELEMENTS (recs); i++)
    {
      char *rec = adif_record_of (data, recs[i].call_tag);
      g_assert_nonnull (strstr (rec, recs[i].want));
      g_free (rec);
    }
  g_assert_null (strstr (data, "SAC-CW"));
  g_free (data);

  logfl_contest_free (sac);
  logfl_contest_free (ww);
  logfl_store_close (s);
}

/* Logs one exchange the way the entry row does, edits the Rcvd text the
 * way the table cell does, both through the store. */
static void
log_then_edit (LogflStore *s, const LogflContest *c, const char *call,
               const char *mode, gint64 ts, const char *const *vals,
               guint n, const char *edited)
{
  GError *err = NULL;
  g_autoptr (LogflExchDef) def = logfl_exch_def_parse (c->exch_def, &err);
  g_assert_no_error (err);
  LogflQso *q = mk_qso (call, "20m", mode, ts);
  q->contest_ref = c->id;
  logfl_exch_apply (def, vals, n, NULL, 0, q);
  g_assert_true (logfl_store_add (s, q, &err));
  g_assert_no_error (err);
  LogflQso *e = logfl_store_get (s, q->id, &err);
  g_assert_no_error (err);
  edit_rcvd (def, e, edited);
  g_assert_true (logfl_store_update (s, e, &err));
  g_assert_no_error (err);
  logfl_qso_free (e);
  logfl_qso_free (q);
}

static guint
count_of (const char *hay, const char *needle)
{
  guint n = 0;
  for (const char *p = hay; (p = strstr (p, needle)); p++)
    n++;
  return n;
}

/* #33 where it was seen: the ADIF export after a Rcvd edit carries the
 * corrected tag, once. CQ WW: EA1KR 1 → 14. CQ WW RTTY: K1AB "05 MA"
 * corrected to the state alone loses its CQZ tag, and the exporter fills
 * the zone from the state instead (logfl_exch_missing_cq_zone) — one CQZ,
 * not the stale 05 next to it. */
static void
test_adif_export_after_rcvd_edit (void)
{
  GError *err = NULL;
  LogflStore *s = mem_store ();
  LogflContest *ww = mk_contest (s, "CQ WW SSB 2026", "CQ-WW",
                                 preset_named ("CQ WW")->exch_def);
  const char *one[] = { "1" };
  log_then_edit (s, ww, "EA1KR", "SSB", 1761300000, one, 1, "14");
  LogflContest *ry = mk_contest (s, "CQ WW RTTY 2026", "CQ-WW-RTTY",
                                 preset_named ("CQ WW RTTY")->exch_def);
  const char *w1[] = { "05", "MA" };
  log_then_edit (s, ry, "K1AB", "RTTY", 1761300100, w1, 2, "MA");

  guint n = 0;
  LogflStoreQuery all = { .contest = LOGFL_QUERY_CONTEST_ALL };
  char *data = logfl_adif_export_data (s, &all, &n, &err);
  g_assert_no_error (err);
  g_assert_cmpuint (n, ==, 2);

  char *rec = adif_record_of (data, "<CALL:5>EA1KR");
  g_assert_nonnull (strstr (rec, "<SRX_STRING:2>14<CQZ:2>14"));
  g_assert_cmpuint (count_of (rec, "<CQZ:"), ==, 1);
  g_free (rec);
  rec = adif_record_of (data, "<CALL:4>K1AB");
  g_assert_nonnull (strstr (rec, "<SRX_STRING:2>MA<STATE:2>MA<CQZ:1>5"));
  g_assert_cmpuint (count_of (rec, "<CQZ:"), ==, 1);
  g_free (rec);
  g_free (data);

  logfl_contest_free (ry);
  logfl_contest_free (ww);
  logfl_store_close (s);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_assert_cmpint (argc, >=, 2);   /* meson passes data/cty.dat */
  cty_path = argv[1];
  g_test_add_func ("/contest/exch-def-roundtrip", test_exch_def_roundtrip);
  g_test_add_func ("/contest/exch-def-errors", test_exch_def_errors);
  g_test_add_func ("/contest/qso-validity", test_qso_validity);
  g_test_add_func ("/contest/backfill-validity", test_backfill_validity);
  g_test_add_func ("/contest/backfill-waertty", test_backfill_waertty);
  g_test_add_func ("/contest/cab-categories", test_cab_categories);
  g_test_add_func ("/contest/backfill-cab", test_backfill_cab);
  g_test_add_func ("/contest/presets", test_presets);
  g_test_add_func ("/contest/exch-apply", test_exch_apply);
  g_test_add_func ("/contest/exch-remirror", test_exch_remirror);
  g_test_add_func ("/contest/store-crud", test_contest_crud);
  g_test_add_func ("/contest/migrate-v1", test_migrate_v1);
  g_test_add_func ("/contest/serial-dup-scoping", test_serial_dup_scoping);
  g_test_add_func ("/contest/delete-semantics", test_delete_semantics);
  g_test_add_func ("/contest/adif-roundtrip", test_adif_roundtrip);
  g_test_add_func ("/contest/adif-export-scoped", test_adif_export_scoped);
  g_test_add_func ("/contest/adif-serial-quirks", test_adif_serial_quirks);
  g_test_add_func ("/contest/id-for-mode", test_contest_id_for_mode);
  g_test_add_func ("/contest/adif-contest-id-by-mode",
                   test_adif_export_contest_id_by_mode);
  g_test_add_func ("/contest/adif-export-after-rcvd-edit",
                   test_adif_export_after_rcvd_edit);
  g_test_add_func ("/contest/score/roundtrip", test_score_roundtrip);
  g_test_add_func ("/contest/score/errors", test_score_errors);
  g_test_add_func ("/contest/score/wpx-prefix", test_wpx_prefix);
  g_test_add_func ("/contest/score/yodx", test_score_yodx);
  g_test_add_func ("/contest/score/cqww", test_score_cqww);
  g_test_add_func ("/contest/score/cqwwrtty", test_score_cqwwrtty);
  g_test_add_func ("/contest/waz-zone", test_waz_zone);
  g_test_add_func ("/contest/missing-cq-zone", test_missing_cq_zone);
  g_test_add_func ("/contest/score/wpx", test_score_wpx);
  g_test_add_func ("/contest/score/euhfc", test_score_euhfc);
  g_test_add_func ("/contest/score/wae", test_score_wae);
  g_test_add_func ("/contest/score/waertty", test_score_waertty);
  g_test_add_func ("/contest/score/sac", test_score_sac);
  g_test_add_func ("/contest/score/iaru", test_score_iaru);
  g_test_add_func ("/contest/score/lzdx", test_score_lzdx);
  g_test_add_func ("/contest/score/arrl10", test_score_arrl10);
  g_test_add_func ("/contest/grid-distance", test_grid_distance);
  g_test_add_func ("/contest/exch-ft", test_exch_ft);
  g_test_add_func ("/contest/dup-any-mode", test_dup_any_mode);
  g_test_add_func ("/contest/score/ft-challenge", test_score_ftc);
  g_test_add_func ("/contest/score/mult-scope", test_score_mult_scope);
  g_test_add_func ("/contest/expects-text", test_expects_text);
  g_test_add_func ("/contest/score/unavailable", test_score_unavailable);
  return g_test_run ();
}
