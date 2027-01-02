#include "gstruntimesdp.h"
#include <gst/rtsp/gstrtspruntimeclient.h>
#include <gio/gio.h>
#include <gst/rtp/gstrtppayloads.h>
#include <gst/sdp/gstsdpmessage.h>
#include <string.h>

typedef struct
{
  int scope, type;
  const char *value;
} Field;
struct _GstRuntimeSdp
{
  GstSDPMessage *message;
  gchar **lines;
  GArray *fields;
  GPtrArray *formats;
};
static gboolean
decimal (const char *v, guint64 maximum)
{
  if (!v || !*v)
    return FALSE;
  guint64 n = 0;
  for (const guchar *p = (const guchar *)v; *p; p++)
    {
      if (!g_ascii_isdigit (*p) || n > (maximum - (*p - '0')) / 10)
        return FALSE;
      n = n * 10 + (*p - '0');
    }
  return n <= maximum;
}
static gboolean
digits (const char *v)
{
  if (!v || !*v)
    return FALSE;
  for (const guchar *p = (const guchar *)v; *p; p++)
    if (!g_ascii_isdigit (*p))
      return FALSE;
  return TRUE;
}
static gboolean
token (const char *v)
{
  if (!v || !*v)
    return FALSE;
  for (const guchar *p = (const guchar *)v; *p; p++)
    if (*p <= 32 || *p >= 127 || strchr ("()<>@,;:\\[]\"", *p))
      return FALSE;
  return TRUE;
}
static gboolean
typed_time (const char *v, gboolean sign)
{
  if (sign && *v == '-')
    v++;
  gsize n = strlen (v);
  if (n && strchr ("dhms", v[n - 1]))
    n--;
  if (!n)
    return FALSE;
  for (gsize i = 0; i < n; i++)
    if (!g_ascii_isdigit (v[i]))
      return FALSE;
  return n == strlen (v) || n + 1 == strlen (v);
}
/* The caps reader takes the leading payload number with sscanf/atoi and
 * the rtpmap clock with atoi. Keep those conversions in signed range even
 * on media that the caller might never select. */
static gboolean
fits_int (const char *text)
{
  gint64 value = g_ascii_strtoll (text, NULL, 10);
  return value >= G_MININT && value <= G_MAXINT;
}

static gboolean
validate_value (char type, const char *value)
{
  /* These fields are retained for the caller, but none supplies a media
   * endpoint, a clock or an attribute to the caps reader. */
  if (strchr ("octr", type))
    {
      while (*value)
        {
          gsize length = strcspn (value, " \t");
          if (length >= 8192)
            return FALSE;
          value += length;
          value += strspn (value, " \t");
        }
      return TRUE;
    }
  if (!*value)
    return type == 's';
  if (type == 'v')
    return !strcmp (value, "0");
  if (strchr ("siuep", type))
    return TRUE;
  if (type == 'a' || type == 'k' || type == 'b')
    {
      const char *colon = strchr (value, ':');
      gchar *key = colon ? g_strndup (value, colon - value) : g_strdup (value);
      gboolean ok = token (key) && strlen (key) < 8192;
      if (ok && colon && type == 'a'
          && (!strcmp (key, "rtpmap") || !strcmp (key, "fmtp")
              || !strcmp (key, "framesize") || !strcmp (key, "rtcp-fb")))
        {
          ok = fits_int (colon + 1);
          if (!strcmp (key, "rtpmap"))
            {
              const char *name = strchr (colon + 1, ' ');
              const char *rate = name ? strchr (name, '/') : NULL;
              if (rate)
                ok = ok && fits_int (rate + 1);
            }
        }
      g_free (key);
      if (type == 'b')
        ok = ok && colon && decimal (colon + 1, G_MAXUINT32);
      return ok;
    }
  if (type == 'm')
    {
      guint tokens = 1;
      for (const char *p = value; *p; p++)
        if (*p == ' ' && ++tokens > 4096)
          return FALSE;
    }
  gchar **parts = g_strsplit (value, " ", -1);
  guint count = g_strv_length (parts);
  gboolean ok = TRUE;
  for (guint i = 0; i < count; i++)
    if (!*parts[i] || strlen (parts[i]) >= 8192)
      ok = FALSE;
  switch (type)
    {
    case 'm':
      {
        ok = ok && count >= 4 && token (parts[0]) && token (parts[2]);
        if (ok)
          {
            gchar **range = g_strsplit (parts[1], "/", -1);
            guint n = g_strv_length (range);
            ok = n <= 2 && decimal (range[0], 65535)
                 && (n == 1 || (decimal (range[1], 65535) && strcmp (range[1], "0")));
            g_strfreev (range);
            gboolean seen[128] = { FALSE };
            for (guint i = 3; ok && i < count; i++)
              {
                ok = token (parts[i]);
                if (g_str_has_prefix (parts[2], "RTP/"))
                  {
                    /* A camera may list a non-RTP format name on an unrelated
                     * application section. It can never yield RTP caps. */
                    if ((!strcmp (parts[0], "application")
                         || (g_str_has_prefix (parts[0], "application/")
                             && parts[0][strlen ("application/")]))
                        && !digits (parts[i]))
                      continue;
                    ok = ok && decimal (parts[i], 127);
                    if (ok)
                      {
                        guint pt = atoi (parts[i]);
                        ok = !seen[pt];
                        seen[pt] = TRUE;
                      }
                  }
              }
          }
        break;
      }
    case 'z':
      ok = ok && count >= 2 && count % 2 == 0;
      for (guint i = 0; ok && i < count; i++)
        ok = i % 2 ? typed_time (parts[i], TRUE) : digits (parts[i]);
      break;
    default:
      ok = FALSE;
    }
  g_strfreev (parts);
  return ok;
}
static gboolean parse_lines (GstRuntimeSdp *s, const gchar *charset);

static gboolean
fields (GstRuntimeSdp *s, const guint8 *data, gsize length)
{
  /* Protect the existing parser's materialization and fixed token workspace.
   * This is an input buffer bound, not a cumulative session/media quota. */
  if (!length || length > 16 * 1024 * 1024 || memchr (data, 0, length))
    return FALSE;
  guint lines = 1;
  gsize line_length = 0;
  for (gsize i = 0; i < length; i++)
    {
      if (data[i] == '\n')
        {
          if (++lines > 65536)
            return FALSE;
          line_length = 0;
        }
      else if (++line_length > 65537)
        return FALSE;
    }
  gchar *text = g_strndup ((const char *)data, length);
  s->lines = g_strsplit (text, "\n", -1);
  g_free (text);
  if (g_strv_length (s->lines) > 65536)
    return FALSE;
  /* Session attributes follow s= and i=. Read the charset before
   * decoding these two fields, including each media description. */
  gchar *charset = NULL;
  for (guint i = 0; s->lines[i] && !g_str_has_prefix (s->lines[i], "m="); i++)
    if (g_str_has_prefix (s->lines[i], "a=charset:"))
      {
        charset = g_strdup (s->lines[i] + strlen ("a=charset:"));
        g_strchomp (charset);
        break;
      }
  gboolean valid = parse_lines (s, charset);
  g_free (charset);
  return valid;
}

static gboolean
parse_lines (GstRuntimeSdp *s, const gchar *charset)
{
  int scope = -1;
  guint seen = 0;
  gboolean version = FALSE, origin = FALSE, name = FALSE, time = FALSE;
  gboolean orphan_repeat = FALSE;
  for (guint i = 0; s->lines[i]; i++)
    {
      gchar *line = s->lines[i];
      gsize n = strlen (line);
      if (n && line[n - 1] == '\r')
        line[--n] = 0;
      if (!n)
        continue;
      if (n < 2 || n > 65536 || line[1] != '=' || memchr (line, '\r', n))
        return FALSE;
      for (gsize j = 0; j < n; j++)
        if ((guchar)line[j] < 32 && line[j] != '\t')
          return FALSE;
      char type = line[0];
      if ((type == 's' || type == 'i') && charset && g_ascii_strcasecmp (charset, "UTF-8"))
        {
          gsize written;
          gchar *value = g_convert (line + 2, n - 2, "UTF-8", charset, NULL, &written, NULL);
          if (!value || written > 65534 || memchr (value, 0, written))
            {
              g_free (value);
              return FALSE;
            }
          s->lines[i] = g_strdup_printf ("%c=%s", type, value);
          g_free (value);
          g_free (line);
          line = s->lines[i];
        }
      else if (!g_utf8_validate (line, n, NULL))
        return FALSE;
      if (type == 'm')
        {
          scope++;
          seen = 0;
        }
      /* Scope follows the media boundary, never a field's position.
       * Keep singleton checks even when intervening fields are reordered. */
      const char *allowed = scope < 0 ? "vosiuepcbtrzka" : "micbka";
      const char *position = strchr (allowed, type);
      if (!position)
        return FALSE;
      guint bit = 1u << (position - allowed);
      if ((seen & bit) && !strchr (scope < 0 ? "epbtra" : "cbam", type))
        return FALSE;
      seen |= bit;
      if (type == 'v')
        version = TRUE;
      if (type == 'o')
        origin = TRUE;
      if (type == 's')
        name = TRUE;
      if (type == 't')
        time = TRUE;
      if (type == 'r' && !time)
        orphan_repeat = TRUE;
      if (type != 'm' && !validate_value (type, line + 2))
        return FALSE;
      Field f = { scope, type, line + 2 };
      g_array_append_val (s->fields, f);
    }
  /* Track selection has no use for repeat times. A session-only document
   * still has to supply its session metadata in the original scopes. */
  return scope >= 0 || (version && origin && name && time && !orphan_repeat);
}
/* Only media lines and attributes feed the GStreamer media and caps
 * accessors below. Keep the original fields (including trailing padding)
 * separately. This also keeps unused c= and b= values out of GStreamer's
 * numeric conversions. The temporary view cannot outgrow the input plus
 * a final newline. */
static gboolean
parse_media (GstRuntimeSdp *s, gsize length)
{
  GString *view = g_string_sized_new (length + 1);
  guint count = 0;
  gboolean ok = TRUE;
  for (guint i = 0; i < s->fields->len; i++)
    {
      Field *field = &g_array_index (s->fields, Field, i);
      if (field->type != 'm' && field->type != 'a')
        continue;
      g_string_append_c (view, field->type);
      g_string_append_c (view, '=');
      gsize start = view->len;
      g_string_append (view, field->value);
      if (field->type == 'm')
        {
          /* A trailing separator would create a spurious empty format. */
          gsize end = view->len;
          while (end > start && (view->str[end - 1] == ' ' || view->str[end - 1] == '\t'))
            end--;
          g_string_truncate (view, end);
          if (!validate_value ('m', view->str + start))
            {
              ok = FALSE;
              break;
            }
          count++;
        }
      g_string_append_c (view, '\n');
    }
  if (ok && view->len)
    ok = gst_sdp_message_parse_buffer ((guint8 *)view->str, view->len, s->message) == GST_SDP_OK
         && gst_sdp_message_medias_len (s->message) == count;
  g_string_free (view, TRUE);
  return ok;
}

static void
caps_free (gpointer caps)
{
  if (caps)
    gst_caps_unref (caps);
}
int
gst_runtime_sdp_new (const guint8 *data, gsize length, GstRuntimeSdp **result)
{
  if (!result || !data)
    return -2;
  *result = NULL;
  GstRuntimeSdp *s = g_new0 (GstRuntimeSdp, 1);
  s->fields = g_array_new (FALSE, FALSE, sizeof (Field));
  s->formats = g_ptr_array_new_with_free_func (caps_free);
  if (!fields (s, data, length) || gst_sdp_message_new (&s->message) != GST_SDP_OK
      || !parse_media (s, length))
    {
      gst_runtime_sdp_free (s);
      return -2;
    }
  for (guint i = 0; i < gst_sdp_message_medias_len (s->message); i++)
    {
      const GstSDPMedia *m = gst_sdp_message_get_media (s->message, i);
      for (guint j = 0; j < gst_sdp_media_formats_len (m); j++)
        {
          const char *format = gst_sdp_media_get_format (m, j);
          GstCaps *caps = NULL;
          if (g_str_has_prefix (gst_sdp_media_get_proto (m), "RTP/") && decimal (format, 127))
            {
              caps = gst_sdp_media_get_caps_from_media (m, atoi (format));
              if (caps)
                {
                  GstStructure *structure = gst_caps_get_structure (caps, 0);
                  if (!gst_structure_has_field (structure, "encoding-name"))
                    {
                      const GstRTPPayloadInfo *info = gst_rtp_payload_info_for_pt (atoi (format));
                      if (info && info->encoding_name)
                        gst_structure_set (structure, "encoding-name", G_TYPE_STRING,
                                           info->encoding_name, NULL);
                    }
                }
            }
          g_ptr_array_add (s->formats, caps);
        }
    }
  *result = s;
  return 0;
}
void
gst_runtime_sdp_free (GstRuntimeSdp *s)
{
  if (!s)
    return;
  if (s->message)
    gst_sdp_message_free (s->message);
  g_strfreev (s->lines);
  if (s->fields)
    g_array_unref (s->fields);
  if (s->formats)
    g_ptr_array_unref (s->formats);
  g_free (s);
}
guint
gst_runtime_sdp_media_count (GstRuntimeSdp *s)
{
  return s ? gst_sdp_message_medias_len (s->message) : 0;
}
int
gst_runtime_sdp_media (GstRuntimeSdp *s, guint index, GstRuntimeSdpMedia *v)
{
  if (!s || !v || index >= gst_runtime_sdp_media_count (s))
    return -2;
  const GstSDPMedia *m = gst_sdp_message_get_media (s->message, index);
  *v = (GstRuntimeSdpMedia){ gst_sdp_media_get_media (m), gst_sdp_media_get_proto (m),
                             gst_sdp_media_get_port (m), gst_sdp_media_get_num_ports (m),
                             gst_sdp_media_formats_len (m) };
  return 0;
}
int
gst_runtime_sdp_field (GstRuntimeSdp *s, guint index, GstRuntimeSdpField *v)
{
  if (!s || !v || index >= s->fields->len)
    return -2;
  Field *f = &g_array_index (s->fields, Field, index);
  *v = (GstRuntimeSdpField){ f->scope, f->type, f->value };
  return 0;
}
static GstCaps *
format_caps (GstRuntimeSdp *s, guint media, guint format)
{
  if (!s || media >= gst_runtime_sdp_media_count (s))
    return NULL;
  const GstSDPMedia *m = gst_sdp_message_get_media (s->message, media);
  if (format >= gst_sdp_media_formats_len (m))
    return NULL;
  guint offset = format;
  for (guint i = 0; i < media; i++)
    offset += gst_sdp_media_formats_len (gst_sdp_message_get_media (s->message, i));
  return g_ptr_array_index (s->formats, offset);
}
int
gst_runtime_sdp_format (GstRuntimeSdp *s, guint media, guint format, const char **name)
{
  if (!s || !name || media >= gst_runtime_sdp_media_count (s))
    return -2;
  const GstSDPMedia *m = gst_sdp_message_get_media (s->message, media);
  if (format >= gst_sdp_media_formats_len (m))
    return -2;
  *name = gst_sdp_media_get_format (m, format);
  return 0;
}
int
gst_runtime_sdp_parameter (GstRuntimeSdp *s, guint media, guint format, guint index,
                           GstRuntimeSdpParameter *view)
{
  if (!view)
    return -2;
  GstCaps *caps = format_caps (s, media, format);
  if (!caps)
    return 1;
  const GstStructure *structure = gst_caps_get_structure (caps, 0);
  if (index >= (guint)gst_structure_n_fields (structure))
    return 1;
  const char *name = gst_structure_nth_field_name (structure, index);
  const GValue *value = gst_structure_get_value (structure, name);
  *view = (GstRuntimeSdpParameter){ .name = name };
  if (G_VALUE_HOLDS_STRING (value))
    {
      view->type = 1;
      view->text = g_value_get_string (value);
    }
  else if (G_VALUE_HOLDS_INT (value))
    {
      view->type = 2;
      view->number = g_value_get_int (value);
    }
  else if (G_VALUE_HOLDS_UINT (value))
    {
      view->type = 2;
      view->number = g_value_get_uint (value);
    }
  else if (G_VALUE_HOLDS_BOOLEAN (value))
    {
      view->type = 3;
      view->number = g_value_get_boolean (value);
    }
  else
    return -2;
  return 0;
}
static gboolean
control_uri (const char *text)
{
  GUri *uri = g_uri_parse (text, G_URI_FLAGS_ENCODED, NULL);
  if (!uri)
    return FALSE;
  const char *scheme = g_uri_get_scheme (uri), *host = g_uri_get_host (uri);
  gboolean valid
      = scheme && (!g_ascii_strcasecmp (scheme, "rtsp") || !g_ascii_strcasecmp (scheme, "rtsps"))
        && host && *host && !g_uri_get_userinfo (uri) && !g_uri_get_fragment (uri);
  g_uri_unref (uri);
  return valid;
}
static int
resolve_control (GstRuntimeSdp *s, int media, const char *base, char **result,
                 const char **reference)
{
  if (!s || !base || !result || media < -1
      || (media >= 0 && (guint)media >= gst_runtime_sdp_media_count (s)) || !control_uri (base))
    return -2;
  *result = NULL;
  const char *control = NULL;
  for (guint i = 0; i < s->fields->len; i++)
    {
      Field *f = &g_array_index (s->fields, Field, i);
      if (f->scope != media || f->type != 'a')
        continue;
      if (!strcmp (f->value, "control"))
        return -2;
      if (g_str_has_prefix (f->value, "control:"))
        {
          if (control)
            return -2;
          control = f->value + strlen ("control:");
          if (!control[strspn (control, " \t")])
            return -2;
        }
    }
  if (!control)
    return media == 0 && gst_runtime_sdp_media_count (s) == 1
               ? resolve_control (s, -1, base, result, reference)
               : 0;
  *reference = control;
  if (!strcmp (control, "*"))
    *result = g_strdup (base);
  else
    *result = g_uri_resolve_relative (base, control, G_URI_FLAGS_ENCODED, NULL);
  if (!*result || !control_uri (*result))
    {
      g_clear_pointer (result, g_free);
      return -2;
    }
  return 0;
}
int
gst_runtime_sdp_control (GstRuntimeSdp *s, int media, const char *base, char **result)
{
  const char *reference = NULL;
  return resolve_control (s, media, base, result, &reference);
}

/* Some cameras append their track name after the entire presentation
 * URI, even after a query. Compare against the existing SETUP only. */
static gboolean
matches_track (GstRuntimeSdp *s, guint media, const char *base, const char *track)
{
  gchar *resolved = NULL;
  const char *reference = NULL;
  if (resolve_control (s, media, base, &resolved, &reference))
    return FALSE;
  /* Only a single stream can use the presentation itself when neither
   * scope gave a control reference (RFC 2326, appendix C). */
  if (!resolved)
    return gst_runtime_sdp_media_count (s) == 1 && gst_rtsp_runtime_same_control (base, track);
  gboolean matches = gst_rtsp_runtime_same_control (resolved, track);
  g_free (resolved);
  if (matches || !*reference || strchr ("/*?#", *reference) || g_uri_peek_scheme (reference))
    return matches;
  /* The separator keeps the complete validated authority (including
   * scheme and port) intact. No host from the SDP replaces it. */
  gchar *candidate = g_strconcat (base, g_str_has_suffix (base, "/") ? "" : "/",
                                  reference, NULL);
  matches = gst_rtsp_runtime_same_control (candidate, track);
  g_free (candidate);
  return matches;
}

void
gst_runtime_sdp_text_free (char *text)
{
  g_free (text);
}

static GstCaps *
payload_caps (GstRuntimeSdp *s, guint media, guint pt)
{
  const GstSDPMedia *m = gst_sdp_message_get_media (s->message, media);
  for (guint i = 0; i < gst_sdp_media_formats_len (m); i++)
    {
      const gchar *name = gst_sdp_media_get_format (m, i);
      if (decimal (name, 127) && (guint)atoi (name) == pt)
        return format_caps (s, media, i);
    }
  return NULL;
}
static gboolean
number_field (const GstStructure *s, const gchar *name, guint64 expected, gboolean optional)
{
  const GValue *v = gst_structure_get_value (s, name);
  if (!v)
    return optional;
  if (G_VALUE_HOLDS_INT (v))
    return g_value_get_int (v) >= 0 && (guint64)g_value_get_int (v) == expected;
  if (!G_VALUE_HOLDS_STRING (v))
    return FALSE;
  const gchar *text = g_value_get_string (v);
  return decimal (text, G_MAXUINT64) && g_ascii_strtoull (text, NULL, 10) == expected;
}
static gboolean
feedback_allowed (const GstSDPMedia *media, guint payload, guint requested)
{
  if (!requested)
    return TRUE;
  gboolean declared = FALSE;
  guint allowed = 0;
  for (guint i = 0; i < gst_sdp_media_attributes_len (media); i++)
    {
      const GstSDPAttribute *attribute = gst_sdp_media_get_attribute (media, i);
      if (strcmp (attribute->key, "rtcp-fb") || !attribute->value)
        continue;
      declared = TRUE;
      gchar **tokens = g_strsplit_set (attribute->value, " \t", -1);
      const gchar *words[4];
      guint count = 0;
      for (guint j = 0; tokens[j] && count < 4; j++)
        if (*tokens[j])
          words[count++] = tokens[j];
      if (count >= 2 && (!strcmp (words[0], "*")
                         || (decimal (words[0], 127) && atoi (words[0]) == (int) payload)))
        {
          if (!g_ascii_strcasecmp (words[1], "nack"))
            {
              if (count == 2)
                allowed |= 1;
              else if (count == 3 && !g_ascii_strcasecmp (words[2], "pli"))
                allowed |= 2;
            }
          else if (count == 3 && !g_ascii_strcasecmp (words[1], "ccm")
                   && !g_ascii_strcasecmp (words[2], "fir"))
            allowed |= 4;
        }
      g_strfreev (tokens);
    }
  return !declared || (allowed & requested) == requested;
}
/* RTSP descriptions express direction from the client's perspective. */
static gboolean
attributes_match (GstRuntimeSdp *s, guint media, gboolean record, gboolean plain)
{
  int inherited = 3, local = 0;
  gboolean session_seen = FALSE;
  for (guint i = 0; i < s->fields->len; i++)
    {
      Field *f = &g_array_index (s->fields, Field, i);
      if (f->scope != -1 && f->scope != (int)media)
        continue;
      if (plain && f->type == 'k')
        return FALSE;
      if (f->type != 'a')
        continue;
      if (plain && (!strcmp (f->value, "crypto") || g_str_has_prefix (f->value, "crypto:")
                    || !strcmp (f->value, "key-mgmt") || g_str_has_prefix (f->value, "key-mgmt:")))
        return FALSE;
      int direction = !strcmp (f->value, "sendonly")   ? 1
                      : !strcmp (f->value, "recvonly") ? 2
                      : !strcmp (f->value, "sendrecv") ? 3
                      : !strcmp (f->value, "inactive") ? 4
                                                       : 0;
      if (!direction)
        continue;
      if (f->scope == -1)
        {
          if (session_seen)
            return FALSE;
          session_seen = TRUE;
          inherited = direction;
        }
      else
        {
          if (local)
            return FALSE;
          local = direction;
        }
    }
  return ((local ? local : inherited) & (record ? 1 : 2)) != 0;
}
/* What a description may set in the caps of a selected format: its rtpmap and
 * the parameters the payload elements read. The SDP parser turns every fmtp key
 * into a caps field, and the RTP session and jitterbuffer read fields of the
 * same caps that name clocks, header extensions and sources. The peer declares
 * none of those through an fmtp line. Feedback comes from the settings. */
static const gchar *const format_fields[]
    = { "media", "payload", "clock-rate", "encoding-name", "encoding-params",
        /* H264 (RFC 6184), profile-level-id also MPEG4-GENERIC */
        "packetization-mode", "profile", "profile-level-id", "sprop-parameter-sets",
        /* H265 (RFC 7798) */
        "sprop-max-don-diff", "sprop-vps", "sprop-sps", "sprop-pps", "profile-id", "tier-flag",
        "level-id",
        /* JPEG frames past the 2040 pixels of RFC 2435 */
        "x-dimensions",
        /* Opus (RFC 7587) */
        "stereo", "sprop-stereo", "sprop-maxcapturerate",
        /* MPEG4-GENERIC (RFC 3640) */
        "mode", "config", "streamtype", "sizelength", "indexlength", "indexdeltalength",
        "ctsdeltalength", "dtsdeltalength", "randomaccessindication", "streamstateindication",
        "auxiliarydatasizelength", "constantsize", "constantduration", "maxdisplacement", NULL };
static gboolean
format_field (const GstIdStr *name, GValue *value, gpointer data)
{
  (void)value;
  (void)data;
  return g_strv_contains (format_fields, gst_id_str_as_str (name));
}
int
gst_runtime_sdp_select (GstRuntimeSdp *s, guint media, const gchar *base, const gchar *uri,
                        const gchar *profile, const gchar *lower, gboolean record,
                        const GstRuntimeRtpSettings *settings, GstCaps **selected)
{
  if (!s || !settings || !selected || !base || !uri || !profile || !lower
      || media >= gst_runtime_sdp_media_count (s))
    return -2;
  *selected = NULL;
  const GstSDPMedia *m = gst_sdp_message_get_media (s->message, media);
  gchar *protocol = g_strdup_printf ("RTP/%s", profile);
  gchar *suffix = g_ascii_strup (lower, -1);
  gchar *full = g_strdup_printf ("%s/%s", protocol, suffix);
  gboolean valid = (!strcmp (lower, "tcp") || !strcmp (lower, "udp"))
                   && (!g_strcmp0 (gst_sdp_media_get_proto (m), protocol)
                       || !g_strcmp0 (gst_sdp_media_get_proto (m), full))
                   && attributes_match (s, media, record, !strcmp (profile, "AVP")
                                                          || !strcmp (profile, "AVPF"));
  g_free (full);
  g_free (suffix);
  g_free (protocol);
  valid = valid && matches_track (s, media, base, uri);
  for (guint i = 0; i < gst_sdp_media_formats_len (m); i++)
    if (!decimal (gst_sdp_media_get_format (m, i), 127))
      return -2;
  GstCaps *caps = payload_caps (s, media, settings->payload_type);
  if (!valid || !caps || !gst_caps_is_fixed (caps))
    return -2;
  const GstStructure *actual = gst_caps_get_structure (caps, 0);
  if (!number_field (actual, "clock-rate", settings->clock_rate, FALSE))
    return -2;
  if (!feedback_allowed (m, settings->payload_type, settings->feedback))
    return -2;
  if (settings->rtx)
    {
      GstCaps *rtx = payload_caps (s, media, settings->rtx->payload_type);
      if (!rtx || !gst_caps_is_fixed (rtx))
        return -2;
      const GstStructure *rtx_s = gst_caps_get_structure (rtx, 0);
      if (g_ascii_strcasecmp (gst_structure_get_string (rtx_s, "encoding-name")
                                  ? gst_structure_get_string (rtx_s, "encoding-name")
                                  : "",
                              "RTX")
          || !number_field (rtx_s, "apt", settings->payload_type, FALSE)
          || !number_field (rtx_s, "clock-rate", settings->clock_rate, FALSE))
        return -2;
    }
  GstCaps *result = gst_caps_copy (caps);
  gst_structure_set_name (gst_caps_get_structure (result, 0), "application/x-rtp");
  GstStructure *normalized = gst_caps_get_structure (result, 0);
  gst_structure_filter_and_map_in_place_id_str (normalized, format_field, NULL);
  const gchar *hex_fields[] = { "config", "profile-level-id" };
  for (guint i = 0; i < G_N_ELEMENTS (hex_fields); i++)
    {
      const gchar *value = gst_structure_get_string (normalized, hex_fields[i]);
      if (!value)
        continue;
      gchar *lowercase = g_ascii_strdown (value, -1);
      gst_structure_set (normalized, hex_fields[i], G_TYPE_STRING, lowercase, NULL);
      g_free (lowercase);
    }
  const gchar *numbers[]
      = { "packetization-mode", "encoding-params",  "streamtype",        "sizelength",
          "indexlength",        "indexdeltalength", "sprop-max-don-diff" };
  for (guint i = 0; i < G_N_ELEMENTS (numbers); i++)
    {
      const gchar *value = gst_structure_get_string (normalized, numbers[i]);
      if (!value || !decimal (value, G_MAXUINT64))
        continue;
      gchar *canonical = g_strdup_printf ("%" G_GUINT64_FORMAT, g_ascii_strtoull (value, NULL, 10));
      gst_structure_set (normalized, numbers[i], G_TYPE_STRING, canonical, NULL);
      g_free (canonical);
    }
  if (settings->payload && settings->payload->format != GST_RUNTIME_PAYLOAD_RAW)
    {
      GstRuntimePayloadSettings codec = *settings->payload;
      codec.sending = FALSE;
      GstCaps *declared = gst_runtime_payload_caps (&codec);
      if (!declared)
        {
          gst_caps_unref (result);
          return -2;
        }
      /* The depayloader knows one spelling of this mode. */
      const gchar *mode = gst_structure_get_string (normalized, "mode");
      if (codec.format == GST_RUNTIME_PAYLOAD_AAC && mode
          && (!g_ascii_strcasecmp (mode, "AAC-hbr") || !g_ascii_strcasecmp (mode, "AAC_hbr")))
        gst_structure_set (normalized, "mode", G_TYPE_STRING, "AAC-hbr", NULL);
      /* RFC 6184 section 6.2 defaults to single NAL units. The depayloader
       * accepts them, but our payloader can also emit fragments. */
      valid = gst_caps_can_intersect (declared, result);
      if (codec.format == GST_RUNTIME_PAYLOAD_H264)
        valid = valid && (number_field (actual, "packetization-mode", 1, FALSE)
                          || (!record && number_field (actual, "packetization-mode", 0, TRUE)));
      if (codec.format == GST_RUNTIME_PAYLOAD_H265)
        valid = valid && number_field (actual, "sprop-max-don-diff", 0, TRUE);
      if (codec.format == GST_RUNTIME_PAYLOAD_PCMA || codec.format == GST_RUNTIME_PAYLOAD_PCMU)
        valid = valid && number_field (actual, "encoding-params", 1, TRUE);
      if (codec.format == GST_RUNTIME_PAYLOAD_OPUS)
        valid = valid && number_field (actual, "encoding-params", 2, FALSE);
      if (codec.format == GST_RUNTIME_PAYLOAD_AAC)
        valid = valid
                && number_field (actual, "encoding-params", codec.channels, codec.channels == 1)
                && gst_structure_get_string (actual, "config")
                && gst_structure_get_string (actual, "mode")
                && number_field (actual, "streamtype", 5, TRUE)
                && number_field (actual, "sizelength", 13, FALSE)
                && number_field (actual, "indexlength", 3, FALSE)
                && number_field (actual, "indexdeltalength", 3, FALSE);
      gst_caps_unref (declared);
      if (!valid)
        {
          gst_caps_unref (result);
          return -2;
        }
    }
  *selected = result;
  return 0;
}
void
gst_runtime_sdp_selection_free (GstCaps *selection)
{
  if (selection)
    gst_caps_unref (selection);
}
