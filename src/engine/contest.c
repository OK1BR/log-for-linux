/* contest.c — contest exchange templates (see contest.h).
 *
 * Part of log-for-linux. GPL-3.0-or-later.
 */
#include "contest.h"
#include "adif.h"

#include <math.h>
#include <string.h>

GQuark
logfl_contest_error_quark (void)
{
  return g_quark_from_static_string ("logfl-contest-error");
}

static void
exch_field_free (LogflExchField *f)
{
  g_free (f->key);
  g_free (f->label);
  g_free (f->adif_num);
  g_free (f->adif_text);
  g_free (f->cab_placeholder);
  g_free (f);
}

void
logfl_exch_def_free (LogflExchDef *def)
{
  if (!def)
    return;
  g_ptr_array_unref (def->fields);
  if (def->points)
    {
      for (guint i = 0; i < def->points->len; i++)
        g_free (g_array_index (def->points, LogflPtsTerm, i).arg);
      g_array_unref (def->points);
    }
  g_strfreev (def->counts_entities);
  g_free (def->counts_name);
  g_free (def->mult_exch_from);
  g_strfreev (def->mult_exch_text_from);
  g_strfreev (def->mult_area_entities);
  g_strfreev (def->mult_dxcc_except);
  g_clear_pointer (&def->mult_weight, g_hash_table_unref);
  for (int t = 0; t < LOGFL_CAB_N_TAGS; t++)
    {
      g_strfreev (def->cab[t]);
      g_strfreev (def->cab_inside[t]);
    }
  g_free (def->cab_contest);
  g_free (def);
}

/* [cabrillo] key per tag, in LogflCabTag order. */
static const char *const cab_keys[LOGFL_CAB_N_TAGS] = {
  [LOGFL_CAB_OPERATOR] = "operator",       [LOGFL_CAB_BAND] = "band",
  [LOGFL_CAB_POWER] = "power",             [LOGFL_CAB_MODE] = "mode",
  [LOGFL_CAB_TRANSMITTER] = "transmitter", [LOGFL_CAB_ASSISTED] = "assisted",
  [LOGFL_CAB_OVERLAY] = "overlay",         [LOGFL_CAB_STATION] = "station",
};

/* One [cabrillo] list. Values stay verbatim — sponsors add their own
 * (SAC's LOW-BAND, CVA's DUAL) — but each ends up on a header line, so it
 * must be one printable token. A missing key leaves *out NULL (no rule);
 * an empty value yields the empty list. */
static gboolean
cab_list_parse (GKeyFile *kf, const char *key, char ***out, GError **error)
{
  *out = NULL;
  if (!g_key_file_has_key (kf, "cabrillo", key, NULL))
    return TRUE;

  char **raw = g_key_file_get_string_list (kf, "cabrillo", key, NULL, NULL);
  GPtrArray *a = g_ptr_array_new_with_free_func (g_free);
  for (char **v = raw; v && *v; v++)
    {
      g_strstrip (*v);
      if (!**v)
        continue;
      for (const char *c = *v; *c; c++)
        if (!g_ascii_isgraph (*c))
          {
            g_set_error (error, LOGFL_CONTEST_ERROR,
                         LOGFL_CONTEST_ERROR_PARSE,
                         "cabrillo %s value \"%s\" is not one token", key, *v);
            g_ptr_array_unref (a);
            g_strfreev (raw);
            return FALSE;
          }
      g_ptr_array_add (a, g_strdup (*v));
    }
  g_strfreev (raw);
  g_ptr_array_add (a, NULL);
  *out = (char **) g_ptr_array_free (a, FALSE);
  return TRUE;
}

/* ADIF field names: A-Z 0-9 _ after uppercasing, non-empty. */
static char *
adif_name_dup (const char *s, GError **error)
{
  char *up = g_ascii_strup (s, -1);
  g_strstrip (up);
  if (!*up)
    goto bad;
  for (const char *c = up; *c; c++)
    if (!g_ascii_isupper (*c) && !g_ascii_isdigit (*c) && *c != '_')
      goto bad;
  return up;

bad:
  g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
               "\"%s\" is not an ADIF field name", s);
  g_free (up);
  return NULL;
}

static gboolean
type_from_string (const char *s, LogflExchFieldType *out)
{
  static const struct {
    const char *name;
    LogflExchFieldType type;
  } map[] = {
    { "serial", LOGFL_EXCH_SERIAL }, { "number", LOGFL_EXCH_NUMBER },
    { "text", LOGFL_EXCH_TEXT },     { "auto", LOGFL_EXCH_AUTO },
  };
  for (gsize i = 0; i < G_N_ELEMENTS (map); i++)
    if (g_strcmp0 (s, map[i].name) == 0)
      {
        *out = map[i].type;
        return TRUE;
      }
  return FALSE;
}

/* "JW,JX,LA" → upper-cased NULL-terminated list of cty primary prefixes;
 * NULL when it names no entity — an empty list must fail the parse, not
 * quietly rule out (or split) nothing. */
static char **
entity_list_parse (const char *value)
{
  GPtrArray *a = g_ptr_array_new ();
  char **toks = g_strsplit (value, ",", -1);
  for (char **t = toks; *t; t++)
    {
      char *up = g_strstrip (g_ascii_strup (*t, -1));
      if (*up)
        g_ptr_array_add (a, up);
      else
        g_free (up);
    }
  g_strfreev (toks);
  if (a->len == 0)
    {
      g_ptr_array_free (a, TRUE);
      return NULL;
    }
  g_ptr_array_add (a, NULL);
  return (char **) g_ptr_array_free (a, FALSE);
}

/* points= term list: "name[:ARG]=N[/L];…", ordered, first match wins. */
static gboolean
pts_parse (LogflExchDef *def, const char *value, GError **error)
{
  static const struct {
    const char *name;
    LogflPtsKind kind;
    gboolean has_arg;
  } kinds[] = {
    { "country",     LOGFL_PTS_COUNTRY,     TRUE  },
    { "own-country", LOGFL_PTS_OWN_COUNTRY, FALSE },
    { "same-cont",   LOGFL_PTS_SAME_CONT,   FALSE },
    { "other-cont",  LOGFL_PTS_OTHER_CONT,  FALSE },
    { "same-zone",   LOGFL_PTS_SAME_ZONE,   FALSE },
    { "exch-text",   LOGFL_PTS_EXCH_TEXT,   FALSE },
    { "mode",        LOGFL_PTS_MODE,        TRUE  },
    { "grid-km",     LOGFL_PTS_GRID_KM,     TRUE  },
    { "default",     LOGFL_PTS_DEFAULT,     FALSE },
  };

  def->points = g_array_new (FALSE, TRUE, sizeof (LogflPtsTerm));
  char **terms = g_strsplit (value, ";", -1);
  for (char **t = terms; *t; t++)
    {
      g_strstrip (*t);
      if (!**t)
        continue;
      char *eq = strchr (*t, '=');
      if (!eq)
        goto bad;
      *eq = '\0';
      char *name = *t, *arg = strchr (name, ':');
      if (arg)
        *arg++ = '\0';

      gsize k = 0;
      while (k < G_N_ELEMENTS (kinds) && !g_str_equal (name, kinds[k].name))
        k++;
      /* An argument that names nothing ("mode:=4") would match no QSO and
       * score every one of them zero without a word. */
      if (k == G_N_ELEMENTS (kinds) || (arg != NULL) != kinds[k].has_arg
          || (arg && !*g_strstrip (arg)))
        goto bad;
      /* The step is a distance, and the score is divided by it: a whole
       * number of km above zero, nothing else. */
      if (kinds[k].kind == LOGFL_PTS_GRID_KM)
        {
          char *end = NULL;
          if (g_ascii_strtoll (arg, &end, 10) <= 0 || *end)
            goto bad;
        }

      LogflPtsTerm term = { .kind = kinds[k].kind,
                            .arg = arg ? g_ascii_strup (arg, -1) : NULL };
      char *slash = NULL;
      term.points = (int) g_ascii_strtoll (eq + 1, &slash, 10);
      term.points_low =
        slash && *slash == '/' ? (int) g_ascii_strtoll (slash + 1, NULL, 10)
                               : term.points;
      g_array_append_val (def->points, term);
      continue;

    bad:
      g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                   "unknown points term \"%s\"", *t);
      g_strfreev (terms);
      return FALSE;
    }
  g_strfreev (terms);
  return TRUE;
}

/* mult= source list: "country|country-areas|cqzone|zone|exch[:PFX]|
 * exch-text[:LIST]|prefix|call-areas:LIST|dxcc|dxcc-except:LIST", joined
 * with '+'. */
static gboolean
mult_parse (LogflExchDef *def, const char *value, GError **error)
{
  char **toks = g_strsplit (value, "+", -1);
  for (char **t = toks; *t; t++)
    {
      g_strstrip (*t);
      if (g_str_equal (*t, "country"))
        def->mult |= LOGFL_MULT_COUNTRY;
      else if (g_str_equal (*t, "country-areas"))
        def->mult |= LOGFL_MULT_COUNTRY_AREAS;
      else if (g_str_equal (*t, "cqzone"))
        def->mult |= LOGFL_MULT_CQZONE;
      else if (g_str_equal (*t, "zone"))
        def->mult |= LOGFL_MULT_ZONE;
      else if (g_str_has_prefix (*t, "exch-text"))
        {
          def->mult |= LOGFL_MULT_EXCH_TEXT;
          if ((*t)[9] == ':')
            {
              g_strfreev (def->mult_exch_text_from);
              def->mult_exch_text_from = entity_list_parse (*t + 10);
              if (!def->mult_exch_text_from)
                goto bad;
            }
          else if ((*t)[9] != '\0')
            goto bad;
        }
      else if (g_str_has_prefix (*t, "exch"))
        {
          def->mult |= LOGFL_MULT_EXCH;
          if ((*t)[4] == ':')
            def->mult_exch_from = g_ascii_strup (*t + 5, -1);
          else if ((*t)[4] != '\0')
            goto bad;
        }
      else if (g_str_equal (*t, "prefix"))
        def->mult |= LOGFL_MULT_PREFIX;
      else if (g_str_has_prefix (*t, "call-areas:"))
        {
          g_strfreev (def->mult_area_entities);
          def->mult_area_entities = entity_list_parse (*t + 11);
          if (!def->mult_area_entities)
            goto bad;
          def->mult |= LOGFL_MULT_CALL_AREAS;
        }
      else if (g_str_equal (*t, "grid-field"))
        def->mult |= LOGFL_MULT_GRID_FIELD;
      else if (g_str_equal (*t, "dxcc"))
        def->mult |= LOGFL_MULT_DXCC;
      else if (g_str_has_prefix (*t, "dxcc-except:"))
        {
          g_strfreev (def->mult_dxcc_except);
          def->mult_dxcc_except = entity_list_parse (*t + 12);
          if (!def->mult_dxcc_except)
            goto bad;
          def->mult |= LOGFL_MULT_DXCC;
        }
      else
        {
        bad:
          g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                       "unknown mult source \"%s\"", *t);
          g_strfreev (toks);
          return FALSE;
        }
    }
  g_strfreev (toks);
  return TRUE;
}

/* [field:X] cab_placeholder: the sponsor's stand-in for a slot the other
 * side never sends (CQ WW RTTY: "DX" where a W/VE puts the state). It
 * lands on a QSO line, so it must be one printable token; an empty value
 * is no placeholder. */
static gboolean
placeholder_parse (GKeyFile *kf, const char *group, const char *key,
                   LogflExchField *f, GError **error)
{
  char *ph = g_key_file_get_string (kf, group, "cab_placeholder", NULL);
  if (!ph)
    return TRUE;
  g_strstrip (ph);
  for (const char *c = ph; *c; c++)
    if (!g_ascii_isgraph (*c))
      {
        g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                     "field \"%s\" placeholder \"%s\" is not one token",
                     key, ph);
        g_free (ph);
        return FALSE;
      }
  if (*ph)
    f->cab_placeholder = ph;
  else
    g_free (ph);
  return TRUE;
}

static const char *
type_to_string (LogflExchFieldType t)
{
  switch (t)
    {
    case LOGFL_EXCH_SERIAL: return "serial";
    case LOGFL_EXCH_NUMBER: return "number";
    case LOGFL_EXCH_TEXT:   return "text";
    case LOGFL_EXCH_AUTO:   return "auto";
    }
  return "auto";
}

LogflExchDef *
logfl_exch_def_parse (const char *text, GError **error)
{
  g_autoptr (GKeyFile) kf = g_key_file_new ();
  if (!g_key_file_load_from_data (kf, text ? text : "", (gsize) -1,
                                  G_KEY_FILE_NONE, error))
    return NULL;
  if (!g_key_file_has_group (kf, "exchange"))
    {
      g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                   "exchange definition lacks the [exchange] group");
      return NULL;
    }

  LogflExchDef *def = g_new0 (LogflExchDef, 1);
  def->fields =
    g_ptr_array_new_with_free_func ((GDestroyNotify) exch_field_free);
  def->tx_serial =
    g_key_file_get_boolean (kf, "exchange", "tx_serial", NULL);
  def->zero_own_country =
    g_key_file_get_boolean (kf, "exchange", "zero_own_country", NULL);
  char *counts = g_key_file_get_string (kf, "exchange", "counts", NULL);
  if (counts)
    {
      g_strstrip (counts);
      if (g_str_equal (counts, "eu-dx"))
        def->counts = LOGFL_COUNTS_EU_DX;
      else if (g_str_equal (counts, "eu-only"))
        def->counts = LOGFL_COUNTS_EU_ONLY;
      else if (g_str_has_prefix (counts, "entities:")
               && (def->counts_entities = entity_list_parse (counts + 9)))
        def->counts = LOGFL_COUNTS_ENTITIES;
      else if (!g_str_equal (counts, "all") && *counts)
        {
          /* A rule this build does not know must not silently degrade to
           * "everything counts" — fail loud, like an unknown field type. */
          g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                       "unknown counts rule \"%s\"", counts);
          g_free (counts);
          logfl_exch_def_free (def);
          return NULL;
        }
      g_free (counts);
    }
  def->counts_name = g_key_file_get_string (kf, "exchange", "counts_name",
                                            NULL);
  if (def->counts_name && !*g_strstrip (def->counts_name))
    g_clear_pointer (&def->counts_name, g_free);

  char *dup = g_key_file_get_string (kf, "exchange", "dup", NULL);
  if (dup)
    {
      g_strstrip (dup);
      if (g_str_equal (dup, "band"))
        def->dup_any_mode = TRUE;
      else if (!g_str_equal (dup, "band-mode") && *dup)
        {
          /* Loud, like an unknown counts=: under a rule this build does
           * not know it would score dupes, or zero good QSOs. */
          g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                       "unknown dup rule \"%s\"", dup);
          g_free (dup);
          logfl_exch_def_free (def);
          return NULL;
        }
      g_free (dup);
    }

  char *pts = g_key_file_get_string (kf, "exchange", "points", NULL);
  if (pts)
    {
      gboolean ok = pts_parse (def, pts, error);
      g_free (pts);
      if (!ok)
        {
          logfl_exch_def_free (def);
          return NULL;
        }
    }
  char *mult = g_key_file_get_string (kf, "exchange", "mult", NULL);
  if (mult)
    {
      gboolean ok = mult_parse (def, mult, error);
      g_free (mult);
      if (!ok)
        {
          logfl_exch_def_free (def);
          return NULL;
        }
    }
  char *scope = g_key_file_get_string (kf, "exchange", "mult_scope", NULL);
  if (scope)
    {
      g_strstrip (scope);
      if (g_str_equal (scope, "contest"))
        def->mult_per_contest = TRUE;
      else if (g_str_equal (scope, "band-mode"))
        def->mult_per_mode = TRUE;
      else if (g_str_equal (scope, "mode"))
        def->mult_per_contest = def->mult_per_mode = TRUE;
      else if (!g_str_equal (scope, "band") && *scope)
        {
          g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                       "unknown mult scope \"%s\"", scope);
          g_free (scope);
          logfl_exch_def_free (def);
          return NULL;
        }
      g_free (scope);
    }
  char *weight = g_key_file_get_string (kf, "exchange", "mult_weight", NULL);
  if (weight)
    {
      def->mult_weight =
        g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      char **toks = g_strsplit (weight, ";", -1);
      for (char **t = toks; *t; t++)
        {
          g_strstrip (*t);
          if (!**t)
            continue;
          char *colon = strrchr (*t, ':');
          gint64 w = colon ? g_ascii_strtoll (colon + 1, NULL, 10) : 0;
          if (!colon || w <= 0)
            {
              g_set_error (error, LOGFL_CONTEST_ERROR,
                           LOGFL_CONTEST_ERROR_PARSE,
                           "bad mult weight \"%s\"", *t);
              g_strfreev (toks);
              g_free (weight);
              logfl_exch_def_free (def);
              return NULL;
            }
          *colon = '\0';
          g_hash_table_insert (def->mult_weight, g_strdup (*t),
                               GINT_TO_POINTER ((int) w));
        }
      g_strfreev (toks);
      g_free (weight);
    }

  for (int t = 0; t < LOGFL_CAB_N_TAGS; t++)
    {
      char *inside_key = g_strconcat (cab_keys[t], "_inside", NULL);
      gboolean ok = cab_list_parse (kf, cab_keys[t], &def->cab[t], error) &&
                    cab_list_parse (kf, inside_key, &def->cab_inside[t],
                                    error);
      /* Inside of what? Without the entity list the key cannot apply, and
       * a rule that silently never applies is a wrong header waiting. */
      if (ok && def->cab_inside[t] && def->counts != LOGFL_COUNTS_ENTITIES)
        {
          g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                       "cabrillo %s needs a counts=entities: rule",
                       inside_key);
          ok = FALSE;
        }
      g_free (inside_key);
      if (!ok)
        {
          logfl_exch_def_free (def);
          return NULL;
        }
    }

  /* It heads the file the sponsor's robot reads: the characters a CONTEST
   * value may hold (wwrof.org Cabrillo v3 header: A-Z, 0-9, hyphen), or
   * the parse fails — a name the robot cannot place is a log it turns
   * away. */
  def->cab_contest = g_key_file_get_string (kf, "cabrillo", "contest", NULL);
  if (def->cab_contest)
    {
      g_strstrip (def->cab_contest);
      for (const char *c = def->cab_contest; *c; c++)
        if (!g_ascii_isupper (*c) && !g_ascii_isdigit (*c) && *c != '-')
          {
            g_set_error (error, LOGFL_CONTEST_ERROR,
                         LOGFL_CONTEST_ERROR_PARSE,
                         "cabrillo contest \"%s\" is no CONTEST value",
                         def->cab_contest);
            logfl_exch_def_free (def);
            return NULL;
          }
      if (!*def->cab_contest)
        g_clear_pointer (&def->cab_contest, g_free);
    }

  gsize n_keys = 0;
  char **keys =
    g_key_file_get_string_list (kf, "exchange", "fields", &n_keys, NULL);
  for (gsize i = 0; keys && i < n_keys; i++)
    {
      g_strstrip (keys[i]);
      if (!*keys[i])
        continue;
      char *group = g_strdup_printf ("field:%s", keys[i]);

      LogflExchField *f = g_new0 (LogflExchField, 1);
      g_ptr_array_add (def->fields, f);
      f->key = g_strdup (keys[i]);
      f->label = g_key_file_get_string (kf, group, "label", NULL);
      if (!f->label || !*g_strstrip (f->label))
        {
          g_free (f->label);
          f->label = g_strdup (keys[i]);
        }
      f->required = g_key_file_get_boolean (kf, group, "required", NULL);

      char *type = g_key_file_get_string (kf, group, "type", NULL);
      gboolean type_ok =
        !type || type_from_string (g_strstrip (type), &f->type);
      if (!type_ok)
        g_set_error (error, LOGFL_CONTEST_ERROR, LOGFL_CONTEST_ERROR_PARSE,
                     "field \"%s\" has unknown type \"%s\"", keys[i], type);
      g_free (type);

      char *num = g_key_file_get_string (kf, group, "adif_num", NULL);
      char *txt = g_key_file_get_string (kf, group, "adif_text", NULL);
      f->adif_num = !type_ok ? NULL
                  : num ? adif_name_dup (num, error) : g_strdup ("SRX");
      f->adif_text = !type_ok || !f->adif_num ? NULL
                   : txt ? adif_name_dup (txt, error)
                         : g_strdup ("SRX_STRING");
      g_free (num);
      g_free (txt);
      gboolean ok = type_ok && f->adif_num && f->adif_text;
      if (ok)
        ok = placeholder_parse (kf, group, keys[i], f, error);
      g_free (group);
      if (!ok)
        {
          g_strfreev (keys);
          logfl_exch_def_free (def);
          return NULL;
        }
    }
  g_strfreev (keys);
  return def;
}

char *
logfl_exch_def_serialize (const LogflExchDef *def)
{
  g_autoptr (GKeyFile) kf = g_key_file_new ();
  g_key_file_set_boolean (kf, "exchange", "tx_serial", def->tx_serial);
  if (def->counts == LOGFL_COUNTS_ENTITIES)
    {
      char *list = g_strjoinv (",", def->counts_entities);
      char *rule = g_strconcat ("entities:", list, NULL);
      g_key_file_set_value (kf, "exchange", "counts", rule);
      g_free (rule);
      g_free (list);
    }
  else
    g_key_file_set_string (kf, "exchange", "counts",
                           def->counts == LOGFL_COUNTS_EU_DX   ? "eu-dx"
                           : def->counts == LOGFL_COUNTS_EU_ONLY ? "eu-only"
                                                                 : "all");
  if (def->counts_name)
    g_key_file_set_string (kf, "exchange", "counts_name", def->counts_name);
  g_key_file_set_boolean (kf, "exchange", "zero_own_country",
                          def->zero_own_country);
  if (def->dup_any_mode)
    g_key_file_set_string (kf, "exchange", "dup", "band");

  if (def->points)
    {
      static const char *names[] = {
        [LOGFL_PTS_COUNTRY] = "country", [LOGFL_PTS_OWN_COUNTRY] = "own-country",
        [LOGFL_PTS_SAME_CONT] = "same-cont", [LOGFL_PTS_OTHER_CONT] = "other-cont",
        [LOGFL_PTS_SAME_ZONE] = "same-zone", [LOGFL_PTS_EXCH_TEXT] = "exch-text",
        [LOGFL_PTS_MODE] = "mode", [LOGFL_PTS_GRID_KM] = "grid-km",
        [LOGFL_PTS_DEFAULT] = "default",
      };
      GString *s = g_string_new (NULL);
      for (guint i = 0; i < def->points->len; i++)
        {
          const LogflPtsTerm *t = &g_array_index (def->points, LogflPtsTerm, i);
          g_string_append (s, names[t->kind]);
          if (t->arg)
            g_string_append_printf (s, ":%s", t->arg);
          g_string_append_printf (s, "=%d", t->points);
          if (t->points_low != t->points)
            g_string_append_printf (s, "/%d", t->points_low);
          g_string_append_c (s, ';');
        }
      g_key_file_set_value (kf, "exchange", "points", s->str);
      g_string_free (s, TRUE);
    }
  if (def->mult)
    {
      GString *s = g_string_new (NULL);
      static const struct { guint bit; const char *name; } srcs[] = {
        { LOGFL_MULT_COUNTRY, "country" },
        { LOGFL_MULT_COUNTRY_AREAS, "country-areas" },
        { LOGFL_MULT_CQZONE, "cqzone" }, { LOGFL_MULT_ZONE, "zone" },
        { LOGFL_MULT_EXCH, "exch" }, { LOGFL_MULT_EXCH_TEXT, "exch-text" },
        { LOGFL_MULT_PREFIX, "prefix" },
        { LOGFL_MULT_CALL_AREAS, "call-areas" },
        { LOGFL_MULT_DXCC, "dxcc" },
        { LOGFL_MULT_GRID_FIELD, "grid-field" },
      };
      for (gsize i = 0; i < G_N_ELEMENTS (srcs); i++)
        {
          if (!(def->mult & srcs[i].bit))
            continue;
          if (s->len)
            g_string_append_c (s, '+');
          g_string_append (s, srcs[i].name);
          if (srcs[i].bit == LOGFL_MULT_EXCH && def->mult_exch_from)
            g_string_append_printf (s, ":%s", def->mult_exch_from);
          if (srcs[i].bit == LOGFL_MULT_EXCH_TEXT && def->mult_exch_text_from)
            {
              char *list = g_strjoinv (",", def->mult_exch_text_from);
              g_string_append_printf (s, ":%s", list);
              g_free (list);
            }
          if (srcs[i].bit == LOGFL_MULT_CALL_AREAS)
            {
              char *list = g_strjoinv (",", def->mult_area_entities);
              g_string_append_printf (s, ":%s", list);
              g_free (list);
            }
          if (srcs[i].bit == LOGFL_MULT_DXCC && def->mult_dxcc_except)
            {
              char *list = g_strjoinv (",", def->mult_dxcc_except);
              g_string_append_printf (s, "-except:%s", list);
              g_free (list);
            }
        }
      g_key_file_set_value (kf, "exchange", "mult", s->str);
      g_string_free (s, TRUE);
      if (def->mult_per_contest || def->mult_per_mode)
        g_key_file_set_string (kf, "exchange", "mult_scope",
                               !def->mult_per_mode      ? "contest"
                               : def->mult_per_contest  ? "mode"
                                                        : "band-mode");
      if (def->mult_weight)
        {
          GString *w = g_string_new (NULL);
          GHashTableIter it;
          gpointer band, weight;
          g_hash_table_iter_init (&it, def->mult_weight);
          while (g_hash_table_iter_next (&it, &band, &weight))
            g_string_append_printf (w, "%s:%d;", (const char *) band,
                                    GPOINTER_TO_INT (weight));
          g_key_file_set_value (kf, "exchange", "mult_weight", w->str);
          g_string_free (w, TRUE);
        }
    }

  GString *list = g_string_new (NULL);
  for (guint i = 0; i < def->fields->len; i++)
    {
      const LogflExchField *f = def->fields->pdata[i];
      g_string_append (list, f->key);
      g_string_append_c (list, ';');
    }
  g_key_file_set_value (kf, "exchange", "fields", list->str);
  g_string_free (list, TRUE);

  if (def->cab_contest)
    g_key_file_set_string (kf, "cabrillo", "contest", def->cab_contest);
  for (int t = 0; t < LOGFL_CAB_N_TAGS; t++)
    {
      if (def->cab[t])
        g_key_file_set_string_list (kf, "cabrillo", cab_keys[t],
                                    (const char *const *) def->cab[t],
                                    g_strv_length (def->cab[t]));
      if (def->cab_inside[t])
        {
          char *inside_key = g_strconcat (cab_keys[t], "_inside", NULL);
          g_key_file_set_string_list (kf, "cabrillo", inside_key,
                                      (const char *const *) def->cab_inside[t],
                                      g_strv_length (def->cab_inside[t]));
          g_free (inside_key);
        }
    }

  for (guint i = 0; i < def->fields->len; i++)
    {
      const LogflExchField *f = def->fields->pdata[i];
      char *group = g_strdup_printf ("field:%s", f->key);
      g_key_file_set_string (kf, group, "label", f->label);
      g_key_file_set_string (kf, group, "type", type_to_string (f->type));
      g_key_file_set_string (kf, group, "adif_num", f->adif_num);
      g_key_file_set_string (kf, group, "adif_text", f->adif_text);
      g_key_file_set_boolean (kf, group, "required", f->required);
      if (f->cab_placeholder)
        g_key_file_set_string (kf, group, "cab_placeholder",
                               f->cab_placeholder);
      g_free (group);
    }
  return g_key_file_to_data (kf, NULL, NULL);
}

/* --- applying an exchange to a QSO -------------------------------------- */

static gboolean
all_digits (const char *s)
{
  if (!*s)
    return FALSE;
  for (; *s; s++)
    if (!g_ascii_isdigit (*s))
      return FALSE;
  return TRUE;
}

/* Multiple fields may share SRX_STRING (district + something); join on
 * space in field order rather than losing the earlier value. */
static void
join_str (char **slot, const char *val)
{
  if (!*slot)
    {
      *slot = g_strdup (val);
      return;
    }
  char *joined = g_strconcat (*slot, " ", val, NULL);
  g_free (*slot);
  *slot = joined;
}

static void
route_value (LogflQso *q, const char *target, const char *val)
{
  if (g_str_equal (target, "SRX"))
    q->srx = g_ascii_strtoll (val, NULL, 10);
  else if (g_str_equal (target, "STX"))
    q->stx = g_ascii_strtoll (val, NULL, 10);
  else if (g_str_equal (target, "SRX_STRING"))
    join_str (&q->srx_string, val);
  else if (g_str_equal (target, "STX_STRING"))
    join_str (&q->stx_string, val);
  else if (g_str_equal (target, "GRIDSQUARE"))
    {
      /* The grid has a column of its own, and is the exchange where a
       * contest takes it for one (FT Challenge): into the column, and into
       * SRX_STRING like every exchange value — see below. */
      g_free (q->gridsquare);
      q->gridsquare = g_strdup (val);
      join_str (&q->srx_string, val);
    }
  else
    {
      /* Not a store column — ride in extras as a regular ADIF tag, the
       * same shape the ADIF writer emits (M2). Mirror the value into
       * SRX_STRING as well: exchange consumers (the Cabrillo writer, the
       * table's Rcvd column) read only the exchange columns, never extras,
       * so a zone routed solely to CQZ/ITUZ would silently vanish from a
       * submitted log. */
      join_str (&q->srx_string, val);
      GString *e = g_string_new (q->extras);
      g_string_append_printf (e, "<%s:%zu>%s", target, strlen (val), val);
      g_free (q->extras);
      q->extras = g_string_free (e, FALSE);
    }
}

void
logfl_exch_apply (const LogflExchDef *def,
                  const char *const *values, guint n_values,
                  const char *my_exch, guint serial,
                  LogflQso *qso)
{
  if (def->tx_serial && serial > 0)
    qso->stx = serial;
  if (my_exch)
    {
      char *mine = g_strstrip (g_ascii_strup (my_exch, -1));
      if (*mine)
        join_str (&qso->stx_string, mine);
      g_free (mine);
    }

  guint n = MIN (n_values, def->fields->len);
  for (guint i = 0; i < n; i++)
    {
      const LogflExchField *f = def->fields->pdata[i];
      if (!values[i])
        continue;
      char *v = g_strstrip (g_ascii_strup (values[i], -1));
      if (*v)
        {
          gboolean numeric =
            f->type != LOGFL_EXCH_TEXT && all_digits (v);
          route_value (qso, numeric ? f->adif_num : f->adif_text, v);
        }
      g_free (v);
    }
}

char *
logfl_exch_serial_format (guint serial)
{
  return g_strdup_printf ("%03u", serial);
}

/* The DXCC entity behind a cty answer. cty.dat carries the WAE-only
 * entities ('*') next to the DXCC ones; a contest that lists DXCC entities
 * means Bear Island when it says Svalbard (SAC rules §2: "Svalbard & Bear
 * Island : JW"), and one that counts them takes Sicily for Italy. Which
 * entity each lies in is the DXCC Entity Code of its row in the ADIF
 * Region enumeration (ADIF 3.1.8, read 2026-11-15): 4U1V 206 Austria,
 * GM/s 279 Scotland, IG9 and IT9 248 Italy, JW/b 259 Svalbard, TA1 390
 * Turkey — here as the cty primary prefixes of those. */
static const char *
dxcc_prefix (const LogflCtyInfo *info)
{
  static const struct { const char *wae, *dxcc; } folds[] = {
    { "4U1V", "OE" }, { "GM/s", "GM" }, { "IG9", "I" },
    { "IT9", "I" },   { "JW/b", "JW" }, { "TA1", "TA" },
  };
  if (info->waedc_only)
    for (gsize i = 0; i < G_N_ELEMENTS (folds); i++)
      if (g_str_equal (info->prefix, folds[i].wae))
        return folds[i].dxcc;
  return info->prefix;
}

static gboolean
entity_listed (char **list, const LogflCtyInfo *info)
{
  const char *pfx = dxcc_prefix (info);
  for (char **e = list; e && *e; e++)
    if (g_ascii_strcasecmp (*e, pfx) == 0)
      return TRUE;
  return FALSE;
}

LogflQsoValidity
logfl_contest_qso_validity (const LogflExchDef *def,
                            const LogflCtyInfo *mine,
                            const LogflCtyInfo *theirs)
{
  /* Unresolved calls never alarm: a cty miss is our gap, not the op's. */
  if (!def || !theirs || !theirs->country)
    return LOGFL_QSO_VALID;

  switch (def->counts)
    {
    case LOGFL_COUNTS_EU_DX:
      /* The QSO must cross the EU boundary — judged from my side when
       * known (OK: EU stations do not count), from theirs alone when
       * my station is unresolved. */
      if (mine && mine->country &&
          (g_str_equal (mine->continent, "EU") ==
           g_str_equal (theirs->continent, "EU")))
        return LOGFL_QSO_NOT_VALID;
      break;
    case LOGFL_COUNTS_EU_ONLY:
      if (!g_str_equal (theirs->continent, "EU"))
        return LOGFL_QSO_NOT_VALID;
      break;
    case LOGFL_COUNTS_ENTITIES:
      if (!entity_listed (def->counts_entities, theirs))
        return LOGFL_QSO_NOT_VALID;
      break;
    case LOGFL_COUNTS_ALL:
    default:
      break;
    }

  if (def->zero_own_country && mine && mine->country &&
      g_str_equal (mine->prefix, theirs->prefix))
    return LOGFL_QSO_ZERO_POINTS;
  return LOGFL_QSO_VALID;
}

gboolean
logfl_exch_expects_text (const LogflExchDef *def, guint field,
                         const LogflCtyInfo *theirs)
{
  if (!def || !theirs || !theirs->prefix || field >= def->fields->len)
    return FALSE;
  /* Only a field that takes both: where the text has a field of its own,
   * the number field still gets its number (CQ WW RTTY, "05 MA"). */
  const LogflExchField *f = def->fields->pdata[field];
  if (f->type != LOGFL_EXCH_AUTO)
    return FALSE;
  /* The same two questions mult_eval asks before it counts the text. */
  if ((def->mult & LOGFL_MULT_EXCH_TEXT) && def->mult_exch_text_from
      && entity_listed (def->mult_exch_text_from, theirs))
    return TRUE;
  return (def->mult & LOGFL_MULT_EXCH) && def->mult_exch_from
         && g_str_equal (theirs->prefix, def->mult_exch_from);
}

const char *const *
logfl_exch_def_cab_values (const LogflExchDef *def, LogflCabTag tag,
                           const LogflCtyInfo *mine)
{
  if (!def || tag < 0 || tag >= LOGFL_CAB_N_TAGS)
    return NULL;
  if (def->cab_inside[tag] && mine && mine->country &&
      entity_listed (def->counts_entities, mine))
    return (const char *const *) def->cab_inside[tag];
  return (const char *const *) def->cab[tag];
}

/* --- scoring (LOG-3) ---------------------------------------------------- */

/* Split "PA/N8BJQ", "K5DJ/1", "OK1BR/P": the longest call-like token is
 * the call, a remaining non-suffix token the portable designator. Both
 * outputs upper-cased; NULL when absent. */
static void
call_split (const char *call, char **main_out, char **desig_out)
{
  *main_out = *desig_out = NULL;
  char *up = g_strstrip (g_ascii_strup (call, -1));
  char **tok = g_strsplit (up, "/", -1);
  g_free (up);

  static const char *const suffixes[] =
    { "P", "M", "MM", "AM", "QRP", "A", "E", "J", NULL };
  for (char **t = tok; *t; t++)
    {
      if (!**t)
        continue;
      gboolean skip = FALSE;
      for (gsize i = 0; suffixes[i]; i++)
        if (g_str_equal (*t, suffixes[i]))
          skip = TRUE;
      /* A bare digit is a call-area designator, never the call. */
      if (strlen (*t) == 1 && g_ascii_isdigit (**t))
        {
          g_free (*desig_out);
          *desig_out = g_strdup (*t);
          continue;
        }
      if (skip)
        continue;
      if (!*main_out || strlen (*t) > strlen (*main_out))
        {
          if (*main_out)
            {
              g_free (*desig_out);
              *desig_out = *main_out;
            }
          *main_out = g_strdup (*t);
        }
      else
        {
          g_free (*desig_out);
          *desig_out = g_strdup (*t);
        }
    }
  g_strfreev (tok);
}

/* "OK1BR"→"OK1", "LY1000XX"→"LY1000": up to and including the last digit;
 * no digit → first two characters + "0" (WPX rules §V.C). */
static char *
token_prefix (const char *tok)
{
  const char *last = NULL;
  for (const char *c = tok; *c; c++)
    if (g_ascii_isdigit (*c))
      last = c;
  if (last)
    return g_strndup (tok, (gsize) (last - tok) + 1);
  return g_strdup_printf ("%.2s0", tok);
}

char *
logfl_wpx_prefix (const char *call)
{
  if (!call || !*call)
    return NULL;
  char *main_tok = NULL, *desig = NULL;
  call_split (call, &main_tok, &desig);
  if (!main_tok)
    {
      g_free (desig);
      return NULL;
    }

  char *pfx;
  if (desig && strlen (desig) == 1 && g_ascii_isdigit (*desig))
    {
      /* Digit designator swaps the call area: K5DJ/1 → K1. */
      char *base = token_prefix (main_tok);
      char *end = base + strlen (base);
      while (end > base && g_ascii_isdigit (end[-1]))
        *--end = '\0';
      pfx = g_strdup_printf ("%s%s", base, desig);
      g_free (base);
    }
  else if (desig)
    pfx = token_prefix (desig);
  else
    pfx = token_prefix (main_tok);
  g_free (main_tok);
  g_free (desig);
  return pfx;
}

/* Numerical call area: a bare digit designator wins (K5DJ/1 → 1), else
 * the last digit of the call's prefix part (JR4ABC → 4); '\0' if none. */
static char
call_area_digit (const char *call)
{
  char *main_tok = NULL, *desig = NULL;
  call_split (call, &main_tok, &desig);
  char d = '\0';
  if (desig && strlen (desig) == 1 && g_ascii_isdigit (*desig))
    d = *desig;
  else if (main_tok)
    {
      const char *last = NULL;
      for (const char *c = main_tok; *c; c++)
        if (g_ascii_isdigit (*c))
          last = c;
      if (last)
        d = *last;
    }
  g_free (main_tok);
  g_free (desig);
  return d;
}

/* WAE DX rules §6: in these entities up to ten numerical call areas count
 * as separate multipliers; elsewhere the entity itself is the multiplier.
 * cty primary prefixes; the UA9 areas are named RA8/RA9/RA0 by the rules. */
static char *
mult_country_area (const LogflCtyInfo *theirs, const char *call)
{
  static const char *const split[] =
    { "K", "VE", "VK", "ZL", "ZS", "JA", "BY", "PY", "UA9", NULL };
  gsize i = 0;
  while (split[i] && !g_str_equal (theirs->prefix, split[i]))
    i++;
  char d = split[i] ? call_area_digit (call) : '\0';
  if (!d)
    return g_strdup (theirs->prefix);
  if (g_str_equal (theirs->prefix, "UA9"))
    return g_strdup_printf ("RA%c", d);
  return g_strdup_printf ("%s%c", theirs->prefix, d);
}

/* SAC rules §8.2 prefix number: "SI3, SK3, SL3, SM3, 7S3, and 8S3 all
 * count for the same (1) multiplier" — the first digit behind the prefix,
 * so the leading digit of 7S/8S/5P/5Q is stepped over; "two or more prefix
 * numbers counts for the area indicated by the first number (e.g., OZ150A
 * counts for OZ1)"; "stations without a prefix number count for the 0th
 * area (e.g., LA/G3XYZ counts for LA0)" — a portable call is judged by its
 * designator, never by the home call. A bare digit designator (SM3ABC/5)
 * is not covered by the rules; it takes the digit, as the WPX prefix does
 * — our reading. */
static char
prefix_number (const char *call)
{
  char *main_tok = NULL, *desig = NULL;
  call_split (call, &main_tok, &desig);
  const char *tok = desig ? desig : main_tok;
  char d = '0';
  if (tok && strlen (tok) == 1 && g_ascii_isdigit (*tok))
    d = *tok;
  else if (tok)
    for (const char *c = tok + 1; *c; c++)
      if (g_ascii_isdigit (*c))
        {
          d = *c;
          break;
        }
  g_free (main_tok);
  g_free (desig);
  return d;
}

/* WPX low bands (§V.B: 7, 3.5 and 1.8 MHz score double). */
static gboolean
band_is_low (const char *band)
{
  return band && (g_str_equal (band, "160m") || g_str_equal (band, "80m")
                  || g_str_equal (band, "40m"));
}

/* The received exchange as tokens: one per field the station sent (see
 * logfl_exch_apply). Empties dropped; free with g_strfreev. */
static char **
exch_tokens (const LogflQso *q)
{
  GPtrArray *a = g_ptr_array_new ();
  char **raw = g_strsplit_set (q->srx_string ? q->srx_string : "",
                               " \t", -1);
  for (char **t = raw; *t; t++)
    if (**t)
      g_ptr_array_add (a, g_strdup (*t));
  g_strfreev (raw);
  g_ptr_array_add (a, NULL);
  return (char **) g_ptr_array_free (a, FALSE);
}

/* Field and square of a Maidenhead locator — "JO70", or the start of a
 * longer one — as the centre of the square in degrees: a field is 20° of
 * longitude by 10° of latitude from 180° W, 90° S, a square 2° by 1°.
 * FALSE for anything else: nothing, a half-typed grid, and the contest
 * sponsors' "ZZ00" for a station that sent none (fields end at R). */
static gboolean
grid_centre (const char *grid, double *lat, double *lon)
{
  if (!grid || strlen (grid) < 4)
    return FALSE;
  char f0 = g_ascii_toupper (grid[0]), f1 = g_ascii_toupper (grid[1]);
  if (f0 < 'A' || f0 > 'R' || f1 < 'A' || f1 > 'R'
      || !g_ascii_isdigit (grid[2]) || !g_ascii_isdigit (grid[3]))
    return FALSE;
  *lon = (f0 - 'A') * 20.0 - 180.0 + (grid[2] - '0') * 2.0 + 1.0;
  *lat = (f1 - 'A') * 10.0 - 90.0 + (grid[3] - '0') * 1.0 + 0.5;
  return TRUE;
}

double
logfl_grid_distance_km (const char *a, const char *b)
{
  double lat1, lon1, lat2, lon2;
  if (!grid_centre (a, &lat1, &lon1) || !grid_centre (b, &lat2, &lon2))
    return -1.0;
  /* Haversine: the shorter arc of the great circle by construction, and
   * steady for two squares side by side, where the cosine form is not. */
  const double rad = G_PI / 180.0;
  double sdlat = sin ((lat2 - lat1) * rad / 2.0);
  double sdlon = sin ((lon2 - lon1) * rad / 2.0);
  double h = sdlat * sdlat
             + cos (lat1 * rad) * cos (lat2 * rad) * sdlon * sdlon;
  return 2.0 * 6371.0 * asin (sqrt (MIN (h, 1.0)));
}

/* The grid an exchange column carries (srx_string, stx_string): its first
 * token when that reads as a locator, cut to the four characters the
 * contests exchange, uppercase. Caller frees; NULL when the side sent
 * none — an empty exchange, or "ZZ00". */
static char *
exch_grid (const char *exch)
{
  if (!exch)
    return NULL;
  while (*exch == ' ' || *exch == '\t')
    exch++;
  double lat, lon;
  return grid_centre (exch, &lat, &lon) ? g_ascii_strup (exch, 4) : NULL;
}

/* CQ zone of a W/VE QTH as the CQ WW RTTY exchange carries it (rules
 * IV.C.3: USPS state codes, DC and the sponsor's 14 Canadian call-area
 * codes), from the WAZ zone definitions (cqww.com/cq_waz_list.htm) laid
 * over the FCC call regions (fcc.gov, amateur call sign systems), both
 * read 2026-09-26. Zone 3: W6, the W7 states AZ ID NV OR UT WA, VE7;
 * zone 4: the W7 states MT WY, W0, W9, W8 but WV, W5, the W4 states AL KY
 * TN, VE3-VE6; zone 5: W1, W2, W3 with DC, the rest of W4, WV, VE1, VE9,
 * VY2, VO1; zone 1: VY1, VE8; zone 2: VO2. 0 for anything else: QC (zone
 * 5 south of the 50th parallel, 2 north) and NU (1 west of 102° W, 2
 * east) name no single zone, and the callers fall back to cty. */
int
logfl_waz_zone_of_qth (const char *qth)
{
  static const struct { const char *code; int zone; } waz[] = {
    { "CA", 3 }, { "AZ", 3 }, { "ID", 3 }, { "NV", 3 }, { "OR", 3 },
    { "UT", 3 }, { "WA", 3 }, { "BC", 3 },
    { "MT", 4 }, { "WY", 4 },
    { "CO", 4 }, { "IA", 4 }, { "KS", 4 }, { "MN", 4 }, { "MO", 4 },
    { "NE", 4 }, { "ND", 4 }, { "SD", 4 },
    { "IL", 4 }, { "IN", 4 }, { "WI", 4 },
    { "MI", 4 }, { "OH", 4 },
    { "AR", 4 }, { "LA", 4 }, { "MS", 4 }, { "NM", 4 }, { "OK", 4 },
    { "TX", 4 },
    { "AL", 4 }, { "KY", 4 }, { "TN", 4 },
    { "ON", 4 }, { "MB", 4 }, { "SK", 4 }, { "AB", 4 },
    { "CT", 5 }, { "ME", 5 }, { "MA", 5 }, { "NH", 5 }, { "RI", 5 },
    { "VT", 5 }, { "NJ", 5 }, { "NY", 5 },
    { "DE", 5 }, { "DC", 5 }, { "MD", 5 }, { "PA", 5 },
    { "FL", 5 }, { "GA", 5 }, { "NC", 5 }, { "SC", 5 }, { "VA", 5 },
    { "WV", 5 },
    { "NS", 5 }, { "NB", 5 }, { "PEI", 5 }, { "NF", 5 },
    { "YT", 1 }, { "NWT", 1 }, { "LB", 2 },
  };
  if (!qth || !*qth)
    return 0;
  for (gsize i = 0; i < G_N_ELEMENTS (waz); i++)
    if (g_ascii_strcasecmp (waz[i].code, qth) == 0)
      return waz[i].zone;
  return 0;
}

/* Their zone: the received exchange when numeric — the station said it
 * itself — else the W/VE QTH the exchange carries (a CQ WW RTTY station
 * whose macro sends the state alone, "MA": the state names the zone,
 * and cty cannot — it goes by prefix, zone 5 for every unlisted US call
 * and for VE3 and VE7 alike), the cty default last (0 = unknown). The
 * zone is the exchange's first token: alone in CQ WW ("15"), ahead of
 * the W/VE QTH in CQ WW RTTY ("05 MA"). */
static int
their_zone (const LogflQso *q, gboolean theirs_ok,
            const LogflCtyInfo *theirs, gboolean cq)
{
  char **tok = exch_tokens (q);
  int z = tok[0] && all_digits (tok[0])
            ? (int) g_ascii_strtoll (tok[0], NULL, 10) : 0;
  if (z <= 0 && cq)
    for (char **t = tok; *t && z <= 0; t++)
      z = logfl_waz_zone_of_qth (*t);
  g_strfreev (tok);
  if (z > 0)
    return z;
  if (theirs_ok)
    return cq ? theirs->cq_zone : theirs->itu_zone;
  return 0;
}

/* The zone a received exchange lacks: the def's first field is the CQ
 * zone and the station sent text without it — a CQ WW RTTY W/VE station
 * whose macro carries the state alone ("599 MA"; rules III ask for both,
 * the state alone is what OK1BR heard on air 2026-09-26). The sponsor's
 * QSO line needs the slot filled, and the QTH names the zone
 * (logfl_waz_zone_of_qth); cty by prefix when it does not (QC, NU, or
 * "DX" typed with no zone) and the caller has one. 0 when nothing is
 * missing — a heard zone is never second-guessed — or nothing was
 * received at all: that gap is the operator's to see. */
int
logfl_exch_missing_cq_zone (const LogflExchDef *def, LogflCty *cty,
                            const LogflQso *q)
{
  if (!def || !q || def->fields->len == 0)
    return 0;
  const LogflExchField *f = def->fields->pdata[0];
  if (f->type != LOGFL_EXCH_NUMBER || g_strcmp0 (f->adif_num, "CQZ") != 0)
    return 0;
  char **tok = exch_tokens (q);
  int z = 0;
  if (tok[0] && !all_digits (tok[0]))
    {
      for (char **t = tok; *t && z <= 0; t++)
        z = logfl_waz_zone_of_qth (*t);
      LogflCtyInfo info;
      if (z <= 0 && cty && q->call
          && logfl_cty_lookup (cty, q->call, &info))
        z = info.cq_zone;
    }
  g_strfreev (tok);
  return z;
}

/* The store's own exchange columns — a value routed there leaves no tag in
 * extras (route_value). */
static gboolean
store_column (const char *target)
{
  return g_str_equal (target, "SRX") || g_str_equal (target, "STX")
         || g_str_equal (target, "SRX_STRING")
         || g_str_equal (target, "STX_STRING");
}

/* The grid is a store column as well, though none of the exchange's: a
 * value routed there sits in gridsquare and, like every exchange value, in
 * SRX_STRING (route_value) — so an edit of the exchange takes the column
 * along, and no tag goes to extras. */
static gboolean
grid_column (const char *target)
{
  return g_str_equal (target, "GRIDSQUARE");
}

void
logfl_exch_remirror (const LogflExchDef *def, LogflQso *qso)
{
  if (!def || !qso)
    return;

  /* Every tag the def can mirror into goes first, also one whose value is
   * gone: IARU "28" edited to "DARC" takes its ITUZ along. A tag of a store
   * column stays — WSJT-X hands its exchange over as <SRX_STRING> in
   * extras, and no field owns that. */
  for (guint i = 0; i < def->fields->len; i++)
    {
      const LogflExchField *f = def->fields->pdata[i];
      const char *names[] = { f->adif_num, f->adif_text };
      for (guint k = 0; k < G_N_ELEMENTS (names); k++)
        if (grid_column (names[k]))
          g_clear_pointer (&qso->gridsquare, g_free);
        else if (!store_column (names[k]))
          {
            char *rest = logfl_adif_extras_drop (qso->extras, names[k]);
            g_free (qso->extras);
            qso->extras = rest;
          }
    }

  /* Then each tag again from the exchange as it reads now, routed the way
   * logfl_exch_apply routes it. srx_string is one token per field that was
   * sent, in field order — the empty ones were skipped — and the serial
   * sits in srx, taken by the first field that routes digits there. A
   * field that wants digits passes a text token on while a later field is
   * left to take it: CQ WW RTTY "MA" alone is the state of a W/VE that
   * sent no zone (logfl_exch_missing_cq_zone reads it the same way), and
   * its STATE tag must survive the edit. */
  char **tok = exch_tokens (qso);
  gboolean serial_open = qso->srx > 0;
  guint t = 0;
  GString *e = g_string_new (qso->extras);
  for (guint i = 0; i < def->fields->len && tok[t]; i++)
    {
      const LogflExchField *f = def->fields->pdata[i];
      if (serial_open && f->type != LOGFL_EXCH_TEXT
          && g_str_equal (f->adif_num, "SRX"))
        {
          serial_open = FALSE;
          continue;
        }
      const char *v = tok[t];
      gboolean digits = all_digits (v);
      if (!digits && i + 1 < def->fields->len
          && (f->type == LOGFL_EXCH_NUMBER || f->type == LOGFL_EXCH_SERIAL))
        continue;
      t++;
      const char *target = f->type != LOGFL_EXCH_TEXT && digits
                             ? f->adif_num : f->adif_text;
      if (grid_column (target))
        {
          g_free (qso->gridsquare);
          qso->gridsquare = g_strdup (v);
        }
      else if (!store_column (target))
        g_string_append_printf (e, "<%s:%zu>%s", target, strlen (v), v);
    }
  g_strfreev (tok);
  g_free (qso->extras);
  if (e->len)
    qso->extras = g_string_free (e, FALSE);
  else
    {
      g_string_free (e, TRUE);
      qso->extras = NULL;
    }
}

gboolean
logfl_exch_def_takes_ft (const LogflExchDef *def)
{
  if (!def || def->tx_serial || def->fields->len == 0)
    return FALSE;
  for (guint i = 0; i < def->fields->len; i++)
    {
      const LogflExchField *f = def->fields->pdata[i];
      if (f->type != LOGFL_EXCH_TEXT || !grid_column (f->adif_text))
        return FALSE;
    }
  return TRUE;
}

void
logfl_exch_apply_ft (const LogflExchDef *def, const char *my_exch,
                     LogflQso *qso)
{
  g_return_if_fail (logfl_exch_def_takes_ft (def) && qso != NULL);

  char *sent = exch_grid (qso->my_gridsquare);
  if (!sent && my_exch)
    {
      sent = g_strstrip (g_ascii_strup (my_exch, -1));
      if (!*sent)
        g_clear_pointer (&sent, g_free);
    }
  g_free (qso->stx_string);
  qso->stx_string = sent;
  g_free (qso->srx_string);
  qso->srx_string = exch_grid (qso->gridsquare);
}

const char *
logfl_exch_def_dup_mode (const LogflExchDef *def, const char *mode)
{
  return def && def->dup_any_mode ? NULL : mode;
}

/* The mode a scoring rule means: "once on phone and once on CW" (ARRL
 * 10 m rules 5.2.1) has SSB, AM and FM for one mode — "PH", the Cabrillo
 * word — and every other mode stands for itself. NULL for no mode. The
 * dup rule is not asked here: it stays call + band + the mode as logged,
 * the same in the entry row and in the score. */
static const char *
mode_class (const char *mode)
{
  if (!mode || !*mode)
    return NULL;
  if (g_ascii_strcasecmp (mode, "SSB") == 0 ||
      g_ascii_strcasecmp (mode, "AM") == 0 ||
      g_ascii_strcasecmp (mode, "FM") == 0 ||
      g_ascii_strcasecmp (mode, "PH") == 0)
    return "PH";
  return mode;
}

static int
pts_eval (const LogflExchDef *def, const LogflQso *q,
          const LogflCtyInfo *mine, gboolean theirs_ok,
          const LogflCtyInfo *theirs)
{
  gboolean low = band_is_low (q->band);
  for (guint i = 0; i < def->points->len; i++)
    {
      const LogflPtsTerm *t = &g_array_index (def->points, LogflPtsTerm, i);
      gboolean match = FALSE;
      switch (t->kind)
        {
        case LOGFL_PTS_COUNTRY:
          match = theirs_ok && g_str_equal (theirs->prefix, t->arg);
          break;
        case LOGFL_PTS_OWN_COUNTRY:
          match = theirs_ok && g_str_equal (theirs->prefix, mine->prefix);
          break;
        case LOGFL_PTS_SAME_CONT:
          match =
            theirs_ok && g_str_equal (theirs->continent, mine->continent);
          break;
        case LOGFL_PTS_OTHER_CONT:
          match =
            theirs_ok && !g_str_equal (theirs->continent, mine->continent);
          break;
        case LOGFL_PTS_SAME_ZONE:
          {
            int tz = their_zone (q, theirs_ok, theirs, FALSE);
            match = tz > 0 && mine->itu_zone > 0 && tz == mine->itu_zone;
          }
          break;
        case LOGFL_PTS_EXCH_TEXT:
          match = q->srx_string && *q->srx_string
                  && !all_digits (q->srx_string);
          break;
        case LOGFL_PTS_MODE:
          {
            /* Both sides through the same reading, so "mode:SSB" means
             * phone just as "mode:PH" does. */
            const char *theirs_m = mode_class (q->mode);
            match = theirs_m
                    && g_ascii_strcasecmp (theirs_m, mode_class (t->arg)) == 0;
          }
          break;
        case LOGFL_PTS_GRID_KM:
          {
            /* Between the grid we sent and the one we got — the two the
             * sponsor's checker has. A QSO whose sent exchange names no
             * grid still has the station's own. */
            char *sent = exch_grid (q->stx_string);
            char *rcvd = exch_grid (q->srx_string);
            double km =
              logfl_grid_distance_km (sent ? sent : q->my_gridsquare, rcvd);
            g_free (sent);
            g_free (rcvd);
            int base = low ? t->points_low : t->points;
            if (km < 0)
              return base;
            return base + (int) (km / (double) g_ascii_strtoll (t->arg, NULL,
                                                                10));
          }
        case LOGFL_PTS_DEFAULT:
          match = TRUE;
          break;
        }
      if (match)
        return low ? t->points_low : t->points;
    }
  return 0;                    /* an unresolved call matches no relation */
}

/* One multiplier candidate: count it if its key is new within the def's
 * scope — the QSO's band, its mode, both or neither — crediting the band
 * weight and appending the label. tag namespaces the source — a YO county
 * "CT" and Portugal's prefix "CT" are two different multipliers and must
 * never swallow each other. */
static void
mult_take (const LogflExchDef *def, const LogflQso *q, const char *tag,
           const char *key, GHashTable *seen, GString *label,
           gint64 *mults)
{
  const char *band = q->band;
  GString *s = g_string_new (NULL);
  if (!def->mult_per_contest)
    g_string_append_printf (s, "%s|", band ? band : "");
  if (def->mult_per_mode)
    {
      const char *mode = mode_class (q->mode);
      char *up = g_ascii_strup (mode ? mode : "", -1);
      g_string_append_printf (s, "%s|", up);
      g_free (up);
    }
  g_string_append_printf (s, "%s|%s", tag, key);
  char *scoped = g_string_free (s, FALSE);
  if (g_hash_table_contains (seen, scoped))
    {
      g_free (scoped);
      return;
    }
  g_hash_table_add (seen, scoped);
  int w = 1;
  if (def->mult_weight && !def->mult_per_contest && band)
    {
      gpointer p = g_hash_table_lookup (def->mult_weight, band);
      if (p)
        w = GPOINTER_TO_INT (p);
    }
  *mults += w;
  if (label->len)
    g_string_append_c (label, ' ');
  g_string_append (label, key);
}

static void
mult_eval (const LogflExchDef *def, const LogflQso *q,
           gboolean theirs_ok, const LogflCtyInfo *theirs,
           GHashTable *seen, GString *label, gint64 *mults)
{
  if ((def->mult & LOGFL_MULT_COUNTRY) && theirs_ok)
    mult_take (def, q, "c", theirs->prefix, seen, label, mults);
  /* The DXCC entity — but not of a station the def lists: in the ARRL
   * 10 m contest a W, VE or XE station is worth its state and nothing on
   * top (see the preset). */
  if ((def->mult & LOGFL_MULT_DXCC) && theirs_ok
      && !entity_listed (def->mult_dxcc_except, theirs))
    mult_take (def, q, "c", dxcc_prefix (theirs), seen, label, mults);
  if ((def->mult & LOGFL_MULT_COUNTRY_AREAS) && theirs_ok)
    {
      char *key = mult_country_area (theirs, q->call);
      mult_take (def, q, "c", key, seen, label, mults);
      g_free (key);
    }
  if ((def->mult & LOGFL_MULT_CALL_AREAS) && theirs_ok)
    {
      const char *ent = dxcc_prefix (theirs);
      if (entity_listed (def->mult_area_entities, theirs))
        {
          /* The entity namespaces the key: Finland's area 0 (OH/G3XYZ) and
           * Aland (OH0) both read "OH0" and are two multipliers. */
          char *tag = g_strdup_printf ("a:%s", ent);
          gsize stem = strlen (ent);
          while (stem > 0 && g_ascii_isdigit (ent[stem - 1]))
            stem--;
          char *key = g_strdup_printf ("%.*s%c", (int) stem, ent,
                                       prefix_number (q->call));
          mult_take (def, q, tag, key, seen, label, mults);
          g_free (key);
          g_free (tag);
        }
      else
        mult_take (def, q, "c", ent, seen, label, mults);
    }
  if (def->mult & (LOGFL_MULT_CQZONE | LOGFL_MULT_ZONE))
    {
      int z = their_zone (q, theirs_ok, theirs,
                          (def->mult & LOGFL_MULT_CQZONE) != 0);
      if (z > 0)
        {
          char *key = g_strdup_printf ("%d", z);
          mult_take (def, q, "z", key, seen, label, mults);
          g_free (key);
        }
    }
  if (q->srx_string && *q->srx_string)
    {
      if ((def->mult & LOGFL_MULT_EXCH)
          && (!def->mult_exch_from
              || (theirs_ok
                  && g_str_equal (theirs->prefix, def->mult_exch_from))))
        {
          char *key = g_ascii_strup (q->srx_string, -1);
          mult_take (def, q, "e", g_strstrip (key), seen, label,
                     mults);
          g_free (key);
        }
      /* Its non-numeric tokens: the whole exchange in IARU ("R1"), the
       * QTH behind the zone in CQ WW RTTY ("05 MA" → MA) — and only from
       * the listed entities when the def names any: a "DX" typed behind
       * a DL zone is no W/VE QTH, and Alaska's "AK" is a country there,
       * not a state (cty names it KL, which is not on the list). */
      if ((def->mult & LOGFL_MULT_EXCH_TEXT)
          && (!def->mult_exch_text_from
              || (theirs_ok
                  && entity_listed (def->mult_exch_text_from, theirs))))
        {
          char **tok = exch_tokens (q);
          for (char **t = tok; *t; t++)
            {
              if (all_digits (*t))
                continue;
              char *key = g_ascii_strup (*t, -1);
              mult_take (def, q, "e", key, seen, label, mults);
              g_free (key);
            }
          g_strfreev (tok);
        }
    }
  if (def->mult & LOGFL_MULT_GRID_FIELD)
    {
      char *grid = exch_grid (q->srx_string);
      if (grid)
        {
          grid[2] = '\0';
          mult_take (def, q, "g", grid, seen, label, mults);
          g_free (grid);
        }
    }
  if (def->mult & LOGFL_MULT_PREFIX)
    {
      char *key = logfl_wpx_prefix (q->call);
      if (key)
        {
          mult_take (def, q, "p", key, seen, label, mults);
          g_free (key);
        }
    }
}

static void
qso_score_free (gpointer p)
{
  LogflQsoScore *sc = p;
  g_free (sc->mult);
  g_free (sc);
}

GHashTable *
logfl_contest_score (const LogflExchDef *def, LogflCty *cty,
                     const char *my_call, const GPtrArray *qsos,
                     LogflContestTotals *totals)
{
  memset (totals, 0, sizeof *totals);
  if (!def || (!def->points && !def->mult))
    return NULL;
  LogflCtyInfo mine;
  if (!cty || !my_call || !*my_call
      || !logfl_cty_lookup (cty, my_call, &mine))
    return NULL;
  totals->have_points = def->points != NULL;
  totals->have_mult = def->mult != 0;

  GHashTable *scores = g_hash_table_new_full (g_int64_hash, g_int64_equal,
                                              g_free, qso_score_free);
  GHashTable *dup =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GHashTable *seen =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  /* The store lists newest first — walk oldest first, so "first QSO" and
   * "new multiplier" mean what they meant on the air. */
  for (guint i = qsos ? qsos->len : 0; i > 0; i--)
    {
      const LogflQso *q = qsos->pdata[i - 1];
      LogflQsoScore *sc = g_new0 (LogflQsoScore, 1);
      gint64 *k = g_new (gint64, 1);
      *k = q->id;
      g_hash_table_replace (scores, k, sc);

      if (!q->call || !*q->call)
        continue;
      /* Once per band and mode — or once per band, where the def says so
       * (FT Challenge: FT4 after FT8 on one band is a dupe). */
      char *dupkey = g_strdup_printf ("%s|%s|%s", q->call,
                                      q->band ? q->band : "",
                                      def->dup_any_mode || !q->mode
                                        ? "" : q->mode);
      if (g_hash_table_contains (dup, dupkey))
        {
          g_free (dupkey);       /* dupe: 0 points, no multiplier */
          continue;
        }
      g_hash_table_add (dup, dupkey);

      LogflCtyInfo theirs;
      gboolean theirs_ok = logfl_cty_lookup (cty, q->call, &theirs);
      LogflQsoValidity v =
        logfl_contest_qso_validity (def, &mine, theirs_ok ? &theirs : NULL);
      if (v == LOGFL_QSO_NOT_VALID)
        continue;

      if (def->points && v != LOGFL_QSO_ZERO_POINTS)
        {
          sc->points = pts_eval (def, q, &mine, theirs_ok, &theirs);
          totals->points += sc->points;
        }
      if (def->mult)
        {
          GString *label = g_string_new (NULL);
          mult_eval (def, q, theirs_ok, &theirs, seen, label,
                     &totals->mults);
          if (label->len)
            sc->mult = g_string_free (label, FALSE);
          else
            g_string_free (label, TRUE);
        }
    }
  g_hash_table_unref (dup);
  g_hash_table_unref (seen);

  totals->total = !totals->have_points ? totals->mults
                : totals->have_mult    ? totals->points * totals->mults
                                       : totals->points;
  return scores;
}

/* Scoring rule text per preset — shared between the preset definitions
 * below and the backfill table, so a contest created before LOG-3 gets
 * exactly the rule a fresh preset copy would carry. Sources at the
 * presets; all verified 2026-08-28. */
#define PTS_CQWW   "own-country=0;same-cont=1;other-cont=3;"
#define MULT_CQWW  "cqzone+country"
/* CQ WW RTTY is a contest of its own (cqwwrtty.com/rules.htm IV, read
 * 2026-09-26): a same-country QSO scores 1, never 0, and the W/VE QTH —
 * the text behind the zone, from K and VE only — is a third multiplier
 * next to zones and countries. */
#define PTS_CQWWRTTY  "own-country=1;same-cont=2;other-cont=3;"
#define MULT_CQWWRTTY "cqzone+country+exch-text:K,VE"
#define PTS_WPX    "own-country=1;same-cont=1/2;other-cont=3/6;"
#define MULT_WPX   "prefix"
#define PTS_IARU   "exch-text=1;same-zone=1;same-cont=3;other-cont=5;"
#define MULT_IARU  "zone+exch-text"
#define PTS_OKOM   "own-country=2;same-cont=3;other-cont=5;"
#define MULT_OKOM  "exch+country"
#define PTS_EUHFC  "default=1;"
#define MULT_EUHFC "exch"
#define PTS_WAE    "default=1;"
#define MULT_WAE   "country-areas"
#define WEIGHT_WAE "80m:4;40m:3;20m:2;15m:2;10m:2;"
#define PTS_CVA    "own-country=2;same-cont=3;other-cont=4;"
#define MULT_CVA   "exch:PY+country"
#define PTS_SARTG  "own-country=5;same-cont=10;other-cont=15;"
#define PTS_YODX   "country:YO=8;own-country=1;same-cont=2;other-cont=4;"
#define MULT_YODX  "exch:YO+country"
/* SAC rules §2, as cty primary prefixes: Svalbard (Bear Island folds into
 * it), Jan Mayen, Norway, Finland, Aland, Market Reef, Greenland, Faroe,
 * Denmark, Sweden, Iceland. */
#define ENT_SAC    "JW,JX,LA,OH,OH0,OJ0,OX,OY,OZ,SM,TF"
#define PTS_SAC    "default=1;"
#define MULT_SAC   "call-areas:" ENT_SAC
/* LZ DX (lzdx.bfra.bg/rulesen.html, read 2026-11-12): the IARU HF shape
 * with a country term in front — LZ lies in our continent, so its 10 must
 * be asked first; the district is the received text, from LZ alone. */
#define PTS_LZDX   "country:LZ=10;same-cont=1;other-cont=3;"
#define MULT_LZDX  "zone+exch-text:LZ"
/* ARRL 10 m (rules v2.0 for 2026, arrl.org/10-meter, read 2026-11-15): the
 * points go by the QSO's mode; the state or province is the received text
 * — from the W/VE and Mexican entities and from Alaska and Hawaii, which
 * "count as US states" (5.2.2.1). The DXCC term leaves out that very
 * list; why, at the preset. */
#define ENT_ARRL10  "K,KL,KH6,VE,XE"
#define PTS_ARRL10  "mode:CW=4;mode:PH=2;"
#define MULT_ARRL10 "exch-text:" ENT_ARRL10 "+dxcc-except:" ENT_ARRL10
/* FT Challenge (rttycontesting.com/ft-challenge/rules §5, read
 * 2026-12-01): a point, and one more for each 3000 km between the two grid
 * squares; the grid fields are the multipliers. */
#define PTS_FTC     "grid-km:3000=1;"
#define MULT_FTC    "grid-field"

/* Entry categories per preset ([cabrillo]) — shared with the backfill like
 * the scoring text above. Read 2026-09-20 from the sponsors' rules and
 * their own Cabrillo pages, from an OK single-op seat; the default comes
 * first. Where a sponsor lists no values, the list is what its categories
 * need from the Cabrillo v3 vocabulary (wwrof.org). An empty assisted= or
 * transmitter= means the sponsor's header has no such tag — assistance is
 * open to every category there. */

/* cqww.com/cabrillo.htm value lists; rules V (2026 PDF of 2026-09-05):
 * assisted is a category of its own, so the tag cannot stay out. Overlays
 * V.B; CATEGORY-STATION: DISTRIBUTED is what V.C.4 asks of a
 * Multi-Distributed entry. */
#define CAB_CQWW \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;160M;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=CW;SSB;\n" \
  "transmitter=ONE;TWO;UNLIMITED;\n" \
  "assisted=ASSISTED;NON-ASSISTED;\n" \
  "overlay=CLASSIC;ROOKIE;YOUTH;\n" \
  "station=DISTRIBUTED;\n"
/* cqwwrtty.com/cabrillo.htm value lists (read 2026-09-26). Rules II: five
 * bands only, so no 160M; V.A.2: assisted is a category of its own; V.B
 * names the overlays CLASSIC, ROOKIE and YOUTH with their tags (the
 * Cabrillo page lists only the first two); CATEGORY-STATION: DISTRIBUTED
 * is what V.C.4 asks of a Multi-Distributed entry, as in CQ WW. */
#define CAB_CQWWRTTY \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=RTTY;\n" \
  "transmitter=ONE;TWO;UNLIMITED;\n" \
  "assisted=ASSISTED;NON-ASSISTED;\n" \
  "overlay=CLASSIC;ROOKIE;YOUTH;\n" \
  "station=DISTRIBUTED;\n"
/* cqwpx.com/cabrillo.htm value lists; rules VI (2026 PDF). Assistance is
 * open to all but the CLASSIC overlay, yet the sponsor's page still lists
 * CATEGORY-ASSISTED and its sample header carries it. */
#define CAB_WPX \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;160M;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=CW;SSB;\n" \
  "transmitter=ONE;TWO;UNLIMITED;\n" \
  "assisted=ASSISTED;NON-ASSISTED;\n" \
  "overlay=CLASSIC;ROOKIE;TB-WIRES;YOUTH;\n" \
  "station=DISTRIBUTED;\n"
/* IARU-HF-Rules.pdf v1.21 (contests.arrl.org): SO / SO Unlimited x
 * QRP/LP/HP x Mixed/CW/Phone, MS and M2, a Youth overlay — and no
 * single-band category at all. ARRL lists no values; ELOG.1 names the
 * Cabrillo format of wwrof.org, whose words these are (Phone-Only = SSB,
 * Unlimited = ASSISTED). HQ and council stations are not modeled. */
#define CAB_IARU \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=MIXED;CW;SSB;\n" \
  "transmitter=ONE;TWO;\n" \
  "assisted=ASSISTED;NON-ASSISTED;\n" \
  "overlay=YOUTH;\n"
/* okomdx.crk.cz rules 2026 §3 (EN + CZ): SOAB and SOSB 160-10 m in
 * HP/LP/QRP, MOST, MO2T; §4.2 allows the cluster everywhere, so no
 * assisted tag. The sponsor's tips-hints page documents only the one-line
 * Cabrillo 2.0 "CATEGORY: SINGLE-OP ALL HIGH" and says CATEGORY-OVERLAY is
 * ignored; whether its robot reads the v3 tags written here could not be
 * verified. Not modeled: several categories from one log, and SWL (those
 * logs go by e-mail, §11.3). */
#define CAB_OKOM \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;160M;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=CW;SSB;\n" \
  "transmitter=ONE;TWO;\n" \
  "assisted=\n" \
  "overlay=\n"
/* euhfc_rules_latest.pdf (2026-06-30) §4 and the sponsor's template
 * (log.s5cc.eu/_files/euhfc_cabrillo.txt): single operator, all band
 * only, HIGH/LOW x MIXED/CW/SSB, and QRP; §4g opens assistance to all, and
 * the template has neither a transmitter nor an assisted tag. Not modeled:
 * category 7 (SINGLE-OP-UNLIMITED) — the template names no v3 tags for
 * it. */
#define CAB_EUHFC \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;CHECKLOG;\n" \
  "band=ALL;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=MIXED;CW;SSB;\n" \
  "transmitter=\n" \
  "assisted=\n"
/* darc.de WAE rules §3 (2026 dates): SINGLE-OP LOW, SINGLE-OP HIGH and
 * MULTI-OP — all band only, no QRP, spotting nets open to all; CHECKLOG
 * is in DARC's General Rules §2. DARC lists no Cabrillo values (its FAQ
 * points at wwrof.org) and says nothing on transmitters, so that tag keeps
 * the Cabrillo v3 list. Mode follows the part. */
#define CAB_WAE \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;\n" \
  "power=HIGH;LOW;\n" \
  "mode=CW;SSB;RTTY;\n" \
  "assisted=\n"
/* The RTTY part: §3 holds for all three parts and §12 changes nothing in
 * it (darc.de WAE rules, read 2026-11-12) — the lists of CAB_WAE with the
 * one mode this part is run in. */
#define CAB_WAERTTY \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;\n" \
  "power=HIGH;LOW;\n" \
  "mode=RTTY;\n" \
  "assisted=\n"
/* cvadx.org/regulamento (67th edition, 2026-08-03) §4-§6 and the value
 * lists of the sponsor's validator (cvadx.org/logs/logs.php): DUAL is
 * CVA's own band value for SODB (10 + 80 m); the upload form asks for
 * station and assisted once more. The file itself has to carry EMAIL and
 * LOCATION: EU. */
#define CAB_CVA \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;DUAL;160M;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=CW;SSB;\n" \
  "transmitter=ONE;TWO;\n" \
  "assisted=ASSISTED;NON-ASSISTED;\n" \
  "overlay=ROOKIE;YOUTH;YL;\n" \
  "station=FIXED;EXPEDITION;\n"
/* sartg.com/contest/wwrules.htm (2026) classes A-E and wwcabril.htm: all
 * band or one of 80-10 m, HIGH or LOW, RTTY, a single transmitter
 * throughout; NOTE 2 opens assistance to all classes and the overlay is
 * "not used". The sponsor's page describes the one-line Cabrillo 2.0
 * CATEGORY ("Version 3.0 is also accepted"). The SWL class is not
 * modeled. */
#define CAB_SARTG \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;\n" \
  "mode=RTTY;\n" \
  "transmitter=ONE;\n" \
  "assisted=\n" \
  "overlay=\n"
/* yodx.ro rules PDF (2026) §4: SOAB-MIX-HP/-LP, SOAB-CW, SOAB-SSB, SOSB
 * 80-10 m, MOST — no 160 m, no QRP class, the cluster open to all (§10.3).
 * The sponsor publishes no Cabrillo values at all (its upload form has the
 * entrant confirm the category), so these are the Cabrillo v3 words for
 * what §4 allows; the rules never mention a checklog, hence no operator
 * list. YN and SWL are not modeled. */
#define CAB_YODX \
  "[cabrillo]\n" \
  "band=ALL;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;\n" \
  "mode=MIXED;CW;SSB;\n" \
  "transmitter=ONE;\n" \
  "assisted=\n"
/* sactest.net 2026 rules §4 and the sponsor's template (sactest.net/blog/
 * rules/cabrillo-3-0, "Possible (Non-)Scandinavian entries"): single band
 * and MULTI-MULTI are for Scandinavians only, Low Band (80 + 40 m) for
 * everybody else — LOW-BAND and WIRE-ONLY are SAC's own values. No 160 m,
 * and no assisted tag: §4.7 opens assistance to all but the CLASSIC
 * overlay. EXPLORER, still in the template, left the rules in 2026. NB
 * sactest.net/blog/rules/ kept serving the 2023 text. */
#define CAB_SAC \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;LOW-BAND;\n" \
  "band_inside=ALL;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=CW;SSB;\n" \
  "transmitter=ONE;\n" \
  "transmitter_inside=ONE;UNLIMITED;\n" \
  "assisted=\n" \
  "overlay=CLASSIC;ROOKIE;TB-WIRES;WIRE-ONLY;\n" \
  "station=FIXED;MOBILE;PORTABLE;EXPEDITION;\n"
/* lzdx.bfra.bg/rulesen.html "Station Entry Categories" (read 2026-11-12):
 * SINGLE-OP ALL in MIXED / CW / SSB, each HIGH or LOW; SINGLE-OP ALL MIXED
 * QRP; single band 80-10 m (MIXED, HIGH only); MULTI-OP SINGLE-TX — no
 * 160 m, one transmitter throughout, the cluster and skimmers open to
 * all, so no assisted tag. The sponsor lists no Cabrillo values (the
 * rules point at wwrof.org/cabrillo), so these are the v3 words for what
 * the rules allow; they never mention a checklog, hence no operator list.
 * SWL is not modeled. Single band is one class to the robot: a header of
 * 20M / LOW / CW came back as SINGLE-OP 20M HIGH MIXED (2026-11-28). */
#define CAB_LZDX \
  "[cabrillo]\n" \
  "band=ALL;80M;40M;20M;15M;10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=MIXED;CW;SSB;\n" \
  "transmitter=ONE;\n" \
  "assisted=\n"
/* ARRL 10 m rules v2.0 (2026), "Entry Categories" v1.6: Single Operator
 * and Single Operator Unlimited (spotting assistance = ASSISTED) in QRP /
 * Low / High as Mixed, CW-only or Phone-only; Multioperator Single
 * Transmitter, Mixed only; Checklog; a Limited Antennas overlay for both
 * single-op kinds. ARRL lists no values (ELOG.1 points at
 * wwrof.org/cabrillo), so these are the ones in the 2025 logs ARRL took
 * and published (contests.arrl.org public logs, read 2026-11-15):
 * CATEGORY-BAND: 10M, CATEGORY-MODE: SSB for Phone-only, and
 * CATEGORY-OVERLAY: LIMITED, the same word out of five loggers. The Youth
 * box of v2.0 sits on the upload form, not in the file. */
#define CAB_ARRL10 \
  "[cabrillo]\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=10M;\n" \
  "power=HIGH;LOW;QRP;\n" \
  "mode=MIXED;CW;SSB;\n" \
  "transmitter=ONE;\n" \
  "assisted=ASSISTED;NON-ASSISTED;\n" \
  "overlay=LIMITED;\n"
/* FT Challenge rules §3 and the header on the sponsor's Cabrillo page
 * (rttycontesting.com/ft-challenge/cabrillo, read 2026-12-01): Single
 * Operator Low (100 W) or QRP (5 W), Multi Operator Low, all band only;
 * one overlay, CLASSIC (one radio; two are allowed otherwise, 7.17).
 * "QSO finding assistance is permitted in all entry categories" (7.12)
 * and the sponsor's header carries CATEGORY-ASSISTED: ASSISTED. Over
 * 100 W a log is a checklog (7.15) — HIGH is there for that entry alone.
 * CATEGORY-MODE in the sponsor's header is RTTY, in a contest where "only
 * FT4 and FT8 modes are permitted" (7.11): DIGI, the Cabrillo v3 word for
 * them, comes first, RTTY stays for a robot that insists on its sample.
 * The upload form asks for operator, overlay and power once more.
 * CONTEST: FT-CHALLENGE heads the sponsor's sample. */
#define CAB_FTC \
  "[cabrillo]\n" \
  "contest=FT-CHALLENGE\n" \
  "operator=SINGLE-OP;MULTI-OP;CHECKLOG;\n" \
  "band=ALL;\n" \
  "power=LOW;QRP;HIGH;\n" \
  "mode=DIGI;RTTY;\n" \
  "transmitter=ONE;TWO;\n" \
  "assisted=ASSISTED;\n" \
  "overlay=CLASSIC;\n"

guint
logfl_contest_backfill_validity (LogflStore *s, GError **error)
{
  static const struct {
    const char *adif_prefix;
    const char *counts;          /* NULL = leave counts at "all" */
    gboolean    zero_own;
    const char *points;          /* LOG-3 scoring; NULL = none known */
    const char *mult;
    const char *scope;
    const char *weight;
    const char *counts_name;     /* rides with an entities: counts rule */
  } rules[] = {
    /* Prefix match, first row wins: the RTTY part must sit above the bare
     * DARC-WAEDC, which would otherwise hand it the CW/SSB validity — and
     * WAE rules §12 lift the continental limit there, so from an EU seat
     * every European QSO would stop counting. */
    { "DARC-WAEDC-RTTY", NULL, FALSE, PTS_WAE,   MULT_WAE,   NULL, WEIGHT_WAE,
      NULL },
    { "DARC-WAEDC", "eu-dx",   FALSE, PTS_WAE,   MULT_WAE,   NULL, WEIGHT_WAE,
      NULL },
    { "EU-HF",      "eu-only", FALSE, PTS_EUHFC, MULT_EUHFC, NULL, NULL, NULL },
    /* Prefix match, first row wins: RTTY must sit above the bare CQ-WW,
     * which would otherwise hand it the CW/SSB rule (0 own country). */
    { "CQ-WW-RTTY", NULL,      FALSE, PTS_CQWWRTTY, MULT_CQWWRTTY, NULL,
      NULL, NULL },
    { "CQ-WW",      NULL,      TRUE,  PTS_CQWW,  MULT_CQWW,  NULL, NULL, NULL },
    { "CQ-WPX",     NULL,      FALSE, PTS_WPX,   MULT_WPX,   "contest", NULL,
      NULL },
    { "IARU-HF",    NULL,      FALSE, PTS_IARU,  MULT_IARU,  NULL, NULL, NULL },
    { "OK-OM-DX",   NULL,      FALSE, PTS_OKOM,  MULT_OKOM,  NULL, NULL, NULL },
    { "CVA-DX",     NULL,      FALSE, PTS_CVA,   MULT_CVA,   NULL, NULL, NULL },
    { "SARTG-RTTY", NULL,      FALSE, PTS_SARTG, NULL,       NULL, NULL, NULL },
    { "YOHFDX",     NULL,      FALSE, PTS_YODX,  MULT_YODX,  NULL, NULL, NULL },
    { "SAC-", "entities:" ENT_SAC, FALSE, PTS_SAC, MULT_SAC, NULL, NULL,
      "Scandinavian" },
    { "LZ DX",      NULL,      FALSE, PTS_LZDX,  MULT_LZDX,  NULL, NULL, NULL },
    /* Prefix match, first row wins: ARRL-10-GHZ, the 10 GHz and Up
     * contest, shares the prefix and has nothing of the 10 m rule. */
    { "ARRL-10-GHZ", NULL,     FALSE, NULL,      NULL,       NULL, NULL, NULL },
    { "ARRL-10",    NULL,      FALSE, PTS_ARRL10, MULT_ARRL10, "mode", NULL,
      NULL },
  };
  /* Category lists go by the whole ADIF id, not a prefix: CQ-WW-RTTY is a
   * contest of its own and must not be handed the CW/SSB lists. The bare
   * CQ-WW / CQ-WPX are what the presets prefill and the store keeps — the
   * part goes on at export, from the mode (logfl_contest_id_for_mode). */
  static const struct {
    const char *adif_id;
    const char *cab;
  } cab_rules[] = {
    { "CQ-WW", CAB_CQWW },     { "CQ-WW-CW", CAB_CQWW },
    { "CQ-WW-SSB", CAB_CQWW }, { "CQ-WW-RTTY", CAB_CQWWRTTY },
    { "CQ-WPX", CAB_WPX },
    { "CQ-WPX-CW", CAB_WPX },  { "CQ-WPX-SSB", CAB_WPX },
    { "IARU-HF", CAB_IARU },   { "OK-OM-DX", CAB_OKOM },
    { "EU-HF", CAB_EUHFC },    { "DARC-WAEDC-CW", CAB_WAE },
    { "DARC-WAEDC-SSB", CAB_WAE }, { "DARC-WAEDC-RTTY", CAB_WAERTTY },
    { "CVA-DX-CW", CAB_CVA },  { "CVA-DX-SSB", CAB_CVA },
    { "SARTG-RTTY", CAB_SARTG }, { "YOHFDX", CAB_YODX },
    { "SAC-CW", CAB_SAC },     { "SAC-SSB", CAB_SAC },
    { "LZ DX", CAB_LZDX },     { "ARRL-10", CAB_ARRL10 },
  };

  GPtrArray *list = logfl_store_contest_list (s, error);
  if (!list)
    return 0;

  guint n = 0;
  for (guint i = 0; i < list->len; i++)
    {
      LogflContest *c = list->pdata[i];
      if (!c->adif_id || !c->exch_def)
        continue;
      gsize r = 0;
      while (r < G_N_ELEMENTS (rules) &&
             !g_str_has_prefix (c->adif_id, rules[r].adif_prefix))
        r++;
      const char *cab = NULL;
      for (gsize k = 0; k < G_N_ELEMENTS (cab_rules) && !cab; k++)
        if (g_str_equal (c->adif_id, cab_rules[k].adif_id))
          cab = cab_rules[k].cab;
      if (r == G_N_ELEMENTS (rules) && !cab)
        continue;
      gboolean known = r < G_N_ELEMENTS (rules);

      /* Edit the keyfile in place — a parse/serialize round trip would
       * drop keys this build does not know. Each backfill applies only
       * while the def names none of its keys: an operator's own edit —
       * including an explicit counts=all — is never overridden. */
      g_autoptr (GKeyFile) kf = g_key_file_new ();
      if (!g_key_file_load_from_data (kf, c->exch_def, (gsize) -1,
                                      G_KEY_FILE_NONE, NULL) ||
          !g_key_file_has_group (kf, "exchange"))
        continue;

      gboolean want_validity =
        known && (rules[r].counts || rules[r].zero_own) &&
        !g_key_file_has_key (kf, "exchange", "counts", NULL) &&
        !g_key_file_has_key (kf, "exchange", "zero_own_country", NULL);
      gboolean want_scoring =
        known && (rules[r].points || rules[r].mult) &&
        !g_key_file_has_key (kf, "exchange", "points", NULL) &&
        !g_key_file_has_key (kf, "exchange", "mult", NULL);
      gboolean want_cab = cab && !g_key_file_has_group (kf, "cabrillo");
      if (!want_validity && !want_scoring && !want_cab)
        continue;

      if (want_validity)
        {
          if (rules[r].counts)
            g_key_file_set_string (kf, "exchange", "counts",
                                   rules[r].counts);
          if (rules[r].counts_name)
            g_key_file_set_string (kf, "exchange", "counts_name",
                                   rules[r].counts_name);
          if (rules[r].zero_own)
            g_key_file_set_boolean (kf, "exchange", "zero_own_country",
                                    TRUE);
        }
      if (want_scoring)
        {
          if (rules[r].points)
            g_key_file_set_value (kf, "exchange", "points",
                                  rules[r].points);
          if (rules[r].mult)
            g_key_file_set_value (kf, "exchange", "mult", rules[r].mult);
          if (rules[r].scope)
            g_key_file_set_string (kf, "exchange", "mult_scope",
                                   rules[r].scope);
          if (rules[r].weight)
            g_key_file_set_value (kf, "exchange", "mult_weight",
                                  rules[r].weight);
        }
      if (want_cab)
        {
          g_autoptr (GKeyFile) src = g_key_file_new ();
          g_key_file_load_from_data (src, cab, (gsize) -1, G_KEY_FILE_NONE,
                                     NULL);
          /* An operator who set counts= to something else keeps it (see
           * above) — and a def without the entity list cannot carry the
           * _inside keys, the parser refuses them. */
          char *counts = g_key_file_get_string (kf, "exchange", "counts",
                                                NULL);
          gboolean entities = counts && g_str_has_prefix (counts, "entities:");
          g_free (counts);
          char **cab_names = g_key_file_get_keys (src, "cabrillo", NULL, NULL);
          for (char **k = cab_names; k && *k; k++)
            {
              if (!entities && g_str_has_suffix (*k, "_inside"))
                continue;
              char *v = g_key_file_get_value (src, "cabrillo", *k, NULL);
              g_key_file_set_value (kf, "cabrillo", *k, v ? v : "");
              g_free (v);
            }
          g_strfreev (cab_names);
        }
      g_free (c->exch_def);
      c->exch_def = g_key_file_to_data (kf, NULL, NULL);
      if (!logfl_store_contest_update (s, c, error))
        break;
      n++;
    }
  g_ptr_array_unref (list);
  return n;
}

/* --- the id a QSO goes out under ----------------------------------------- */

/* Contests run in parts by mode under one set of rules — one preset serves
 * the CW and the SSB weekend. (WAE's RTTY weekend has a preset of its own
 * for what rules §12 change, yet stays a part of the family: an RTTY QSO
 * logged under the CW/SSB preset still goes out as -RTTY.) ADIF 3.1.7
 * lists no bare CQ-WW or SAC, only CQ-WW-CW / CQ-WW-SSB / SAC-CW /
 * SAC-SSB … (adif.org Contest_ID enumeration, read 2026-10-24), and
 * cqww.com/cabrillo.htm takes CONTEST: CQ-WW-CW or CQ-WW-SSB, "the only
 * two that are accepted". A contest made from a preset stores the id the
 * preset carries — bare (CQ-WW) or the part the preset was written for
 * (SAC-CW); which part the log goes out under is settled here, from the
 * QSO's mode, when the file is written (issue #27: a SAC SSB log would have
 * gone out as SAC-CW, a CQ WW log as the bare CQ-WW). The parts listed are
 * the ones ADIF knows for the family; a sibling that shares the prefix but
 * is a contest of its own with its own preset (CQ-WW-RTTY, CQ-WPX-RTTY) is
 * deliberately not among them, so it stays itself whatever mode a QSO
 * carries. */
static const struct {
  const char *family;          /* the id without its part */
  const char *const parts[4];  /* NULL-terminated */
} contest_parts[] = {
  { "CQ-WW",      { "CW", "SSB", NULL } },
  { "CQ-WPX",     { "CW", "SSB", NULL } },
  { "SAC",        { "CW", "SSB", NULL } },
  { "DARC-WAEDC", { "CW", "SSB", "RTTY", NULL } },
  { "CVA-DX",     { "CW", "SSB", NULL } },
};

/* ADIF mode → the part it belongs to; NULL for a mode that names no part
 * (FT8 in a CW/SSB contest). Phone is one part — an FM QSO on 10 m in CQ WW
 * SSB goes out as CQ-WW-SSB — unlike the Cabrillo CATEGORY-MODE, which
 * keeps FM apart. */
static const char *
mode_part (const char *mode)
{
  if (!mode || !*mode)
    return NULL;
  if (g_ascii_strcasecmp (mode, "CW") == 0)
    return "CW";
  if (g_ascii_strcasecmp (mode, "SSB") == 0 ||
      g_ascii_strcasecmp (mode, "AM") == 0 ||
      g_ascii_strcasecmp (mode, "FM") == 0)
    return "SSB";
  if (g_ascii_strcasecmp (mode, "RTTY") == 0)
    return "RTTY";
  return NULL;
}

char *
logfl_contest_id_for_mode (const char *adif_id, const char *mode)
{
  if (!adif_id)
    return NULL;
  const char *part = mode_part (mode);
  for (gsize i = 0; part && i < G_N_ELEMENTS (contest_parts); i++)
    {
      const char *fam = contest_parts[i].family;
      gsize len = strlen (fam);
      if (strncmp (adif_id, fam, len) != 0)
        continue;
      /* The family alone, or the family with one of ITS parts — never
       * another suffix: CQ-WW-RTTY shares the prefix and stays itself. */
      const char *rest = adif_id + len;
      if (*rest == '-')
        rest++;
      else if (*rest)
        continue;
      if (*rest && !g_strv_contains (contest_parts[i].parts, rest))
        continue;
      if (!g_strv_contains (contest_parts[i].parts, part))
        continue;                /* RTTY in CQ WW: no part of it */
      return g_strconcat (fam, "-", part, NULL);
    }
  return g_strdup (adif_id);
}

/* --- presets ------------------------------------------------------------ */

/* Validity rules (counts= / zero_own_country) were verified against the
 * sponsors' official rules on 2026-08-08 — house rule: never add a preset
 * without that check. Sources sit at each preset. Scoring rules (points= /
 * mult=) verified the same way on 2026-08-28, always from an OK seat —
 * clauses that cannot apply to an OK entry (CQ WW/WPX NA bonus, YO-side
 * rules) are not modeled, same as the validity rules before them. */
static const LogflContestPreset presets[] = {
  /* cqww.com/rules.htm: everyone works everyone; a same-country QSO scores
   * zero points but still counts for zone/country multipliers. Scoring §IV
   * (2026-08-28): 0 own country / 1 same continent / 3 other continent;
   * mults = CQ zones + countries (DXCC + WAE list — what cty.dat resolves)
   * per band; score = points × mults. */
  { "CQ WW", "CQ-WW",
    "[exchange]\ntx_serial=false\nfields=zone;\nzero_own_country=true\n"
    "points=" PTS_CQWW "\nmult=" MULT_CQWW "\n"
    CAB_CQWW
    "[field:zone]\nlabel=Zone\ntype=number\nadif_num=CQZ\nrequired=true\n",
    "CQ zone (OK = 15)" },
  /* cqwpx.com/rules: everyone works everyone, every QSO >= 1 point.
   * Scoring §V (2026-08-28): other continent 3 (6 on 40/80/160), same
   * continent 1 (2), own country 1 flat; mult = prefixes, once per
   * CONTEST, not per band. */
  { "CQ WPX", "CQ-WPX",
    "[exchange]\ntx_serial=true\nfields=nr;\n"
    "points=" PTS_WPX "\nmult=" MULT_WPX "\nmult_scope=contest\n"
    CAB_WPX
    "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n",
    NULL },
  /* IARU-HF-Rules.pdf (contests.arrl.org): "Any station may be contacted
   * on each band", points 1/3/5 — nothing scores zero. Scoring §5
   * (2026-08-28): HQ/officials (text exchange) 1 before the zone ladder,
   * same ITU zone 1, same continent 3, else 5; mults = zones + HQ
   * abbreviations per band (not mode) — the four officials AC/R1/R2/R3
   * cap themselves at four distinct values. Estimate: zones judged from
   * the received exchange (cty fallback). */
  { "IARU HF", "IARU-HF",
    "[exchange]\ntx_serial=false\nfields=exch;\n"
    "points=" PTS_IARU "\nmult=" MULT_IARU "\n"
    CAB_IARU
    "[field:exch]\nlabel=Zone/HQ\ntype=auto\nadif_num=ITUZ\nrequired=true\n",
    "ITU zone (OK = 28)" },
  /* okomdx.crk.cz CW rules (2026): everyone works everyone — the old
   * OK/OM-with-foreigners-only restriction is gone; an OK station scores
   * even OK-OK (2 points). NB the CRC war statement: QSOs with RU/BY
   * stations are annulled — not modeled here (temporary, "until further
   * notice"). Scoring §6.1/§8/§9 (2026-08-28, OK seat): 2 own country /
   * 3 same continent (OM included) / 5 other; mults = OK/OM counties
   * (the received three-letter code) + countries (DXCC + WAE) per band —
   * §8 lists both types with no exclusion, so an OK/OM station brings its
   * county and its country. /MM's flat 5 points are not modeled. */
  { "OK/OM DX", "OK-OM-DX",
    "[exchange]\ntx_serial=false\nfields=exch;\n"
    "points=" PTS_OKOM "\nmult=" MULT_OKOM "\n"
    CAB_OKOM
    "[field:exch]\nlabel=Nr/District\ntype=auto\nrequired=true\n",
    "district (e.g. APA)" },
  /* Exchange is the two-digit year of the operator's FIRST licence
   * (euhf.s5cc.eu rules) — text, so "01" (= 2001) keeps its zero and the
   * multiplier string survives verbatim. Once per band and mode = exactly
   * the app's contest dup rule. Rules (PDF, updated 2026-06-30): "Only
   * continental Europe contacts count" — hence counts=eu-only. */
  { "EUHFC", "EU-HF",
    /* Scoring §7/§6/§8 (euhfc_rules_latest.pdf, 2026-08-28): 1 point per
     * valid QSO; mult = the received two-digit years, once per band
     * regardless of mode (QSO credit itself is per band AND mode — the
     * app's dup rule); score = points × mults. */
    "[exchange]\ntx_serial=false\nfields=year;\ncounts=eu-only\n"
    "points=" PTS_EUHFC "\nmult=" MULT_EUHFC "\n"
    CAB_EUHFC
    "[field:year]\nlabel=Year\ntype=text\nrequired=true\n",
    "two-digit year of first licence (e.g. 99)" },
  /* WAE, the CW and SSB parts (darc.de rules): RST + progressive serial,
   * "000" when the other side sends none; "a contest QSO can only be
   * conducted between a European and a non-European station" —
   * counts=eu-dx. The RTTY part lifts that limit and has the preset below.
   * The ADIF id is per part — the preset carries the CW one, and the part
   * a QSO goes out under follows its mode (logfl_contest_id_for_mode: the
   * SSB edition gets -SSB from the log itself). Cabrillo CONTEST equals
   * the ADIF id per the WA7BNM master list; DARC's own rules name no
   * value. DARC-WAEDC-CW confirmed live: the DARC robot accepted OK1BR's
   * 2026 log under it. */
  { "WAE DX", "DARC-WAEDC-CW",
    /* Scoring §5/§6/§8 (darc.de WAE rules, 2026-08-28): 1 point per QSO
     * (derived from §8 "total QSOs plus QTCs"); mults = worked entities
     * with numerical call areas split in W VE VK ZL ZS JA BY PY RA8/9/0,
     * weighted 80m×4 / 40m×3 / 20-10m×2. The eu-dx validity restricts an
     * EU seat's mults to non-EU, which is what §6 gives a European
     * station. QTC points are NOT counted (QTC traffic is deferred —
     * issue #12) — the claimed score is a documented underestimate until
     * then. */
    "[exchange]\ntx_serial=true\nfields=nr;\ncounts=eu-dx\n"
    "points=" PTS_WAE "\nmult=" MULT_WAE "\nmult_weight=" WEIGHT_WAE "\n"
    CAB_WAE
    "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n",
    NULL },
  /* WAE, the RTTY part (darc.de WAE rules §12 "Special Rules for RTTY",
   * read 2026-11-12): "there are no continental limits; everybody can work
   * everybody" — OK-OK too. That is why the part has a preset of its own:
   * under eu-dx every European QSO from an OK seat would raise the "not
   * valid" confirmation and score nothing, and a preset's validity cannot
   * be edited in the contest dialog. counts=all is spelled out — it is the
   * rule this preset exists for.
   * Exchange, points, dupes and band weight are those of the other parts:
   * RST + serial from 001, "000" when none is sent, once per band (§5);
   * 1 point per QSO (§8); 80m×4 / 40m×3 / 20-10m×2 (§6). Mults §12: "the
   * European and non-European multipliers indicated in §6 count for all
   * stations" — the WAE-list countries and the non-European DXCC entities
   * alike, call areas split as in §6; with no side filtered out by the
   * validity, that is what country-areas counts.
   * Not modeled: QTC traffic — here every station may send and receive,
   * between different continents only, at most 10 per pair of stations
   * (§12; issue #12) — so the claimed score is an underestimate, more so
   * than on CW/SSB, where an EU seat only receives. Nor §5's "QSOs logged
   * with 000 give only credit, if a new multi is worked with this QSO": a
   * 000 QSO scores its point either way, as in the CW/SSB preset.
   * Cabrillo CONTEST: DARC names no value; DARC-WAEDC-RTTY, the ADIF id,
   * is by analogy with the -CW one. Confirmed live: the DARC robot accepted
   * OK1BR's 2026 log under it. */
  { "WAE DX RTTY", "DARC-WAEDC-RTTY",
    "[exchange]\ntx_serial=true\nfields=nr;\ncounts=all\n"
    "points=" PTS_WAE "\nmult=" MULT_WAE "\nmult_weight=" WEIGHT_WAE "\n"
    CAB_WAERTTY
    "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n",
    NULL },
  /* CVA (cvadx.org/regulamento): we send RS(T) + continent ("599 EU"); PY
   * stations answer with their state — both two-letter TEXT, never a
   * serial. Everyone works everyone (2/3/4 points by distance) — not a
   * PY-only contest despite the exchange shape. The SSB edition's QSOs go
   * out as CVA-DX-SSB by their mode (logfl_contest_id_for_mode). */
  { "CVA DX", "CVA-DX-CW",
    /* Scoring §9-§11 (cvadx.org English rules PDF, 2026-08-28): 2 own
     * country / 3 same continent / 4 other; mults = Brazilian states
     * (the exchange text, PY stations only — everyone else sends their
     * continent, which must not count) + countries per band. "Country"
     * is not pinned to DXCC by the rules; cty.dat is our reading. */
    "[exchange]\ntx_serial=false\nfields=cont;\n"
    "points=" PTS_CVA "\nmult=" MULT_CVA "\n"
    CAB_CVA
    "[field:cont]\nlabel=Cont/State\ntype=text\nrequired=true\n",
    "continent (OK = EU)" },
  /* SARTG WW RTTY (sartg.com/contest/wwrules.htm): everyone works
   * everyone, 5/10/15 points; the rules themselves fix the Cabrillo
   * CONTEST name to SARTG-RTTY. Scoring (2026-08-28): 5 own country /
   * 10 same continent / 15 other. NO mult rule on purpose: the official
   * wording ("Each DXCC country ... including first contact with
   * Australia, Canada, Japan and USA" + call areas) leaves genuinely
   * ambiguous whether the DXCC entity counts on top of the call areas —
   * an ambiguity is not encoded, so the app shows points only. */
  { "SARTG WW RTTY", "SARTG-RTTY",
    "[exchange]\ntx_serial=true\nfields=nr;\n"
    "points=" PTS_SARTG "\n"
    CAB_SARTG
    "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n",
    NULL },
  /* yodx.ro official rules ("Rules for the YO DX HF english.pdf", §5/§6.1):
   * we send RS(T) + serial from 001, YO stations answer with a county
   * abbreviation ("BU") — one AUTO field carries both, exactly like OK/OM
   * DX. Everyone works everyone and nothing scores zero from our seat
   * (8 pts YO / 4 other continent / 2 same continent / 1 same DXCC), hence
   * neither counts= nor zero_own_country. The YO-side rules that do zero
   * out (YO-YO = 0 pts, no county multipliers for YO stations, §6.2/§8.2)
   * are not modeled — they never apply to an OK entry. §7.1 dup = same
   * call+band+mode, which is the app's contest dup rule already. Cabrillo
   * CONTEST is YO-DX-HF (WA7BNM master list), mapped in win.c; YOHFDX is
   * the ADIF 3.1.5 Contest_ID value. */
  { "YO DX", "YOHFDX",
    /* Scoring §6.1/§8.1/§9 (yodx.ro rules, 2026-08-28, non-YO seat):
     * 8 YO station / 4 other continent / 2 same continent / 1 own DXCC —
     * term order matters, YO before own-country before the continents.
     * Mults = YO counties (the received text, YO stations only) + DXCC
     * countries, per band regardless of mode; §8.1 lists both types with
     * no exclusion, so a YO station brings its county and YO itself.
     * /MM's flat 4 points are not modeled. */
    "[exchange]\ntx_serial=true\nfields=exch;\n"
    "points=" PTS_YODX "\nmult=" MULT_YODX "\n"
    CAB_YODX
    "[field:exch]\nlabel=Nr/County\ntype=auto\nrequired=true\n",
    NULL },
  /* SAC (sactest.net "Scandinavian Activity Contest 2026 rules", read
   * 2026-09-18, non-Scandinavian European seat): RS(T) + serial from 001
   * both ways (§6). §7.2 "EUROPEAN stations receive one (1) point for every
   * complete Scandinavian QSO" — nobody else scores, hence counts=entities
   * with the §2 list; Greenland is on it although it lies in North
   * America. Mults §8.2: each prefix number 0-9 in each Scandinavian DXCC
   * entity, per band; score §9 = points × mults. §6 "the same station may
   * be worked once on each band" is the app's dup rule for a one-mode
   * entry. Not modeled, as they never apply to an OK entry: the
   * Scandinavian side (2/3 points, DXCC mults) and the non-European ladder
   * (3 points on 80/40). The 2026 special rule (no entries from Russia and
   * Belarus) changes nothing here — neither is Scandinavian. The ADIF id is
   * per part; the October SSB part's QSOs go out as SAC-SSB by their mode
   * (logfl_contest_id_for_mode). Cabrillo
   * CONTEST equals the ADIF id (sponsor's template, sactest.net
   * rules/cabrillo-3-0); the template's trailing transmitter id is "not
   * used in single-op" per the WWROF QSO spec it refers to, so the writer
   * leaves it out. */
  { "SAC", "SAC-CW",
    "[exchange]\ntx_serial=true\nfields=nr;\n"
    "counts=entities:" ENT_SAC "\ncounts_name=Scandinavian\n"
    "points=" PTS_SAC "\nmult=" MULT_SAC "\n"
    CAB_SAC
    "[field:nr]\nlabel=Nr\ntype=serial\nrequired=true\n",
    NULL },
  /* CQ WW RTTY (cqwwrtty.com/rules.htm, 2026 rules read 2026-09-26): five
   * bands, 80-10 m (II). Exchange RST + CQ zone, and stations in the
   * continental USA and Canada add their QTH — "599 05 MA" (III): a second,
   * optional TEXT field routed to ADIF STATE, labelled State — the rules
   * say QTH, which reads as a place to the operator (Richard, 2026-09-26).
   * Everyone works everyone;
   * IV.B: 3 other continent / 2 same continent / 1 same country — nothing
   * scores zero, unlike CQ WW CW/SSB, hence no zero_own_country. Mults
   * IV.C, each per band: CQ zones + countries (DXCC + WAE + IG9/IH9, what
   * cty.dat resolves) + W/VE QTHs — 48 states, DC and 14 Canadian call
   * areas, the received text counted from K and VE only; KL7 and KH6 are
   * countries, not states (IV.C note), and cty names them KL / KH6, so
   * their text never counts. Cabrillo (cqwwrtty.com/cabrillo.htm):
   * CONTEST: CQ-WW-RTTY, the ADIF id; the QSO line carries zone + QTH on
   * both sides with "DX" as the placeholder for everyone outside W/VE —
   * the writer fills it from cab_placeholder, on our sent side too
   * ("599 15 DX"); X.3 asks LOCATION: DX of us. Not modeled: /MM stations
   * count for the zone only; a Canadian area is the text as received (NF
   * and NL would be two multipliers here, one for the robot) — the claimed
   * score is an estimate. */
  { "CQ WW RTTY", "CQ-WW-RTTY",
    "[exchange]\ntx_serial=false\nfields=zone;qth;\n"
    "points=" PTS_CQWWRTTY "\nmult=" MULT_CQWWRTTY "\n"
    CAB_CQWWRTTY
    "[field:zone]\nlabel=Zone\ntype=number\nadif_num=CQZ\nrequired=true\n"
    "[field:qth]\nlabel=State\ntype=text\nadif_text=STATE\nrequired=false\n"
    "cab_placeholder=DX\n",
    "CQ zone (OK = 15)" },
  /* LZ DX (lzdx.bfra.bg/rulesen.html, read 2026-11-12; the Bulgarian page
   * says the same): 80-10 m, CW and SSB. We send RS(T) + ITU zone
   * ("599 28"), LZ stations answer with a two-letter district ("599 SF",
   * 28 of them) — one AUTO field carries both, the IARU HF shape; the
   * sponsor itself recommends any logger "in IARU contest mode". "Contact
   * as many other participants as possible": everyone works everyone, the
   * own country included, and nothing scores zero — neither counts= nor
   * zero_own_country. "Once on CW and once on SSB on each band" is the
   * app's dup rule.
   * Scoring ("Score calculation"): 10 LZ station / 3 other continent /
   * 1 same continent "(own country included)". Mults of a non-LZ entrant:
   * "the sum of worked ITU zones + worked LZ districts on each band,
   * regardless of the mode"; score = points × mults. The district counts
   * from LZ calls only — text typed behind anybody else's call is no
   * district. The rules do not say whether an LZ station brings its ITU
   * zone next to its district; here it does (cty: 28), the plain reading
   * of "worked ITU zones" — from a seat in zone 28 that is one multiplier
   * at most, on a band where no other zone-28 station was worked.
   * An LZ call gets no zone prefill in the entry row (issue #28 fills the
   * ITU zone from the call): the field is due a district there, and a
   * forgotten overwrite would log 28 in its place —
   * logfl_exch_expects_text.
   * Not modeled, as they never apply to an OK entry: LZ-LZ = 1 point and
   * the DXCC multipliers of LZ entrants; SWL scoring.
   * LZ DX is the ADIF Contest_ID (3.1.8, read 2026-11-12) — with a space,
   * which a Cabrillo CONTEST value cannot hold (wwrof.org header spec:
   * A-Z, 0-9 and hyphen). The sponsor names no value; win.c writes LZ-DX,
   * as another logger does (not1mm's LZ DX plugin). Confirmed live: the
   * BFRA robot accepted OK1BR's 2026 log under it, and its count was the
   * app's — 128 points × (5 zones + 7 districts). */
  { "LZ DX", "LZ DX",
    "[exchange]\ntx_serial=false\nfields=exch;\n"
    "points=" PTS_LZDX "\nmult=" MULT_LZDX "\n"
    CAB_LZDX
    "[field:exch]\nlabel=Zone/District\ntype=auto\nadif_num=ITUZ\n"
    "required=true\n",
    "ITU zone (OK = 28)" },
  /* ARRL 10 m (arrl.org/10-meter: rules v2.0 for 2026, the PDF of
   * 2026-07-24, read 2026-11-15): 28 MHz only, CW and phone. "All stations
   * may contact any other station on both CW and Phone" — no validity
   * rule; "contact stations only once per mode" is the app's dup rule on
   * the one band. We send RS(T) + a serial; W/VE stations — Alaska and
   * Hawaii with them (4.2) — and Mexican ones send their state or
   * province, other DX a serial: one AUTO field.
   * Scoring §5: CW 4 points, phone 2. Multipliers "count once on phone and
   * once on CW" — mult_scope=mode: states + DC, provinces and territories
   * and Mexican states (the received text, from the listed entities
   * alone), and DXCC entities. 5.2.3 says just "DXCC entities"; that a W,
   * VE or XE station brings no entity on top of its state is how ARRL
   * scores it — seven of the 2025 logs ARRL publishes that worked such
   * stations and lost no QSO in checking (OK8URF, OK5ET, KG5UNK with a
   * KH6, KI5EWG with an XE, …), recounted on 2026-11-15, come out at the
   * published multiplier count without the entity, none of them with it
   * (contests.arrl.org public logs and score table). Alaska was in none
   * of them and goes by 5.2.2.1. DXCC, not the WAE list: Sicily counts as
   * Italy — dxcc_prefix.
   * Not modeled: the ITU region of a maritime mobile as a multiplier
   * (5.2.4); the band — a QSO logged off 10 m scores like any other; CW
   * below 28.3 MHz (6.2) and the 36 hours of operating. FM and SSB with
   * one station are two QSOs to the dup rule, yet one mode for the points
   * and the multipliers.
   * ARRL-10 is the ADIF Contest_ID (3.1.8) and the Cabrillo CONTEST alike:
   * the "cabrillo_id" of ARRL's own score table and the header of every
   * 2025 log it published. */
  { "ARRL 10 m", "ARRL-10",
    "[exchange]\ntx_serial=true\nfields=exch;\n"
    "points=" PTS_ARRL10 "\nmult=" MULT_ARRL10 "\nmult_scope=mode\n"
    CAB_ARRL10
    "[field:exch]\nlabel=Nr/State\ntype=auto\nrequired=true\n",
    NULL },
  /* International FT Challenge (rttycontesting.com/ft-challenge: rules
   * headed "5-6 December 2026", FAQ and Cabrillo page, read 2026-12-01):
   * FT4 and FT8 on 80-10 m, worked with the standard messages — the
   * exchange is the 4-character grid, and the SNR rides in the RST
   * columns. "Any station may work any other station": no validity rule.
   * "Stations may be worked once per band regardless of mode (FT4 or
   * FT8)" — dup=band. The second QSO is logged all the same (FAQ: taking
   * it out costs the other station a NIL), it just scores nothing.
   * Scoring §5: "one (1) point plus one (1) point for each 3000 km between
   * Grid Square centers of the QSO partners. (e.g., 5541 km = 2 points).
   * Short-path distances are used"; a multiplier "for each different
   * 2-character Grid Field contacted on each band". The rules do not spell
   * out points × multipliers; the 2025 results do — W1UE's 668,244 is 233
   * multipliers × 2,868, N8HRZ's 582,624 is 238 × 2,448.
   * A station that never sent its grid — non-contesters answer with the
   * report — is "ZZ00" to the sponsor: one point, no multiplier. The log
   * keeps that grid empty (ZZ00 is no locator, and GRIDSQUARE goes out in
   * every ADIF export); the Cabrillo line carries the placeholder, as the
   * sponsor's upload would fill it in.
   * The QSOs come from the FT program over the WSJT-X UDP link, not from
   * the entry row: logfl_exch_def_takes_ft.
   * Not modeled: the 24 hours of scoring time with off times of at least
   * 30 minutes (2.1-2.3 — the sponsor's checker counts them and wants every
   * QSO left in the log); the band — a QSO off the five bands scores like
   * any other.
   * ADIF 3.1.8 lists no Contest_ID for it (adif.org, read 2026-12-01), so
   * the preset prefills none and the QSOs go out in ADIF without one. The
   * Cabrillo CONTEST value, FT-CHALLENGE, is the sponsor's own (the header
   * on its Cabrillo page) and rides in the definition: [cabrillo]
   * contest=. */
  { "FT Challenge", NULL,
    "[exchange]\ntx_serial=false\nfields=grid;\ndup=band\n"
    "points=" PTS_FTC "\nmult=" MULT_FTC "\n"
    CAB_FTC
    "[field:grid]\nlabel=Grid\ntype=text\nadif_text=GRIDSQUARE\n"
    "required=false\ncab_placeholder=ZZ00\n",
    "Grid, 4 characters (JO70)" },
  { "Custom", NULL,
    "[exchange]\ntx_serial=false\nfields=exch;\n"
    "[field:exch]\nlabel=Exch\ntype=auto\nrequired=false\n",
    NULL },
};

const LogflContestPreset *
logfl_contest_presets (guint *n)
{
  *n = G_N_ELEMENTS (presets);
  return presets;
}
