#include <pangu/services/images.h>
#include <pangu/services/model.h>
#include <limits.h>
#include <yyjson.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <stdlib.h>
#include <string.h>
#define MIME(s) ((pangu_slice){s, sizeof(s)-1})
static pangu_slice detect(pangu_slice b) {
  if (b.len >= 8 && !memcmp(b.data, "\x89PNG\r\n\x1a\n", 8)) return MIME("image/png");
  if (b.len >= 3 && !memcmp(b.data, "\xff\xd8\xff", 3)) return MIME("image/jpeg");
  if (b.len >= 6 && (!memcmp(b.data, "GIF87a", 6) || !memcmp(b.data, "GIF89a", 6)))
    return MIME("image/gif");
  if (b.len >= 12 && !memcmp(b.data, "RIFF", 4) && !memcmp(b.data+8, "WEBP", 4))
    return MIME("image/webp");
  if (b.len >= 2 && !memcmp(b.data, "BM", 2)) return MIME("image/bmp");
  return (pangu_slice){0};
}
typedef struct {
  pg_image_info *info;
  int width, height, quality;
  size_t bytes;
} profile;

static int positive(yyjson_val *o, const char *name, int fallback) {
  uint64_t n = yyjson_get_uint(yyjson_obj_get(o,name));
  return n && n <= INT_MAX ? (int)n : fallback;
}
/* The running Core may only carry the selected provider/id. Resolve the
 * matching profile under a brief lease and copy numbers before codec work. */
static pangu_status read_profile(pg_scope *scope, pangu_core *owner, profile *limits) {
  const pangu_model_config *active = pangu_core_active_model(owner);
  if (!active) return PANGU_OK;
  pangu_slice json = active->metadata_json;
  pg_lease *lease = NULL;
  if (!json.len && scope) {
    pg_status st = pg_service_acquire(scope,PG_NAME(PG_MODEL_CATALOG_SERVICE),1,&lease);
    if (st == PG_NOMEM) return PANGU_NOMEM;
    if (st == PG_OK) {
      const pg_model_catalog_service *api = pg_lease_table(lease);
      const pg_model_entry *entry = api->find(pg_lease_context(lease),active->provider,active->id);
      if (entry) json = entry->model.metadata_json;
    }
  }
  yyjson_doc *doc = json.len ? yyjson_read(json.data,json.len,0) : NULL;
  if (lease) pg_lease_release(lease);
  if (!doc) return json.len ? PANGU_TOOL_ERROR : PANGU_OK;
  yyjson_val *input = yyjson_obj_get(yyjson_doc_get_root(doc),"inputLimits");
  yyjson_val *resize = yyjson_obj_get(yyjson_obj_get(input,"images"),"resize");
  limits->width = positive(resize,"maxWidth",limits->width);
  limits->height = positive(resize,"maxHeight",limits->height);
  uint64_t bytes = yyjson_get_uint(yyjson_obj_get(resize,"maxBytes"));
  if (bytes && bytes <= SIZE_MAX) limits->bytes = (size_t)bytes;
  int quality = positive(resize,"jpegQuality",limits->quality);
  if (quality <= 100) limits->quality = quality;
  yyjson_doc_free(doc);
  return PANGU_OK;
}
static void dimensions(const profile *p, int *w, int *h) {
  if (*w > p->width) {
    *h = MAX(1,(int)((double)*h * p->width / *w + 0.5));
    *w = p->width;
  }
  if (*h > p->height) {
    *w = MAX(1,(int)((double)*w * p->height / *h + 0.5));
    *h = p->height;
  }
}
static void size_prepared(GdkPixbufLoader *loader, int width, int height, gpointer ctx) {
  profile *limits = ctx;
  pg_image_info *info = limits->info;
  info->original_width = width;
  info->original_height = height;
  if (width > limits->width || height > limits->height) {
    dimensions(limits,&width,&height);
    gdk_pixbuf_loader_set_size(loader,width,height);
    info->resized = 1;
  }
}
static int fits(const profile *limits, size_t n) {
  return n <= (limits->bytes - 1) / 4 * 3;
}
static pangu_status encode(const char *data, size_t n, char **out, size_t *len) {
  gchar *encoded = g_base64_encode((const guchar *)data, n);
  if (!encoded) return PANGU_NOMEM;
  size_t size = strlen(encoded);
  *out = malloc(size+1);
  if (*out) { memcpy(*out, encoded, size+1); *len = size; }
  g_free(encoded);
  return *out ? PANGU_OK : PANGU_NOMEM;
}
/* Pi image-resize-core.ts: prefer lossless output at each resolution. */
static pangu_status compress_image(GdkPixbuf *image, pangu_core *owner,
                                  char **out, size_t *len, pangu_slice *mime,
                                  const profile *limits) {
  pg_image_info *info = limits->info;
  char first[4];
  g_snprintf(first,sizeof(first),"%d",limits->quality);
  const char *quality[] = {NULL, first, "85", "70", "55", "40"};
  int w = gdk_pixbuf_get_width(image), h = gdk_pixbuf_get_height(image);
  dimensions(limits,&w,&h);
  for (;;) {
    GdkPixbuf *scaled = w == gdk_pixbuf_get_width(image) && h == gdk_pixbuf_get_height(image)
        ? g_object_ref(image) : gdk_pixbuf_scale_simple(image, w, h, GDK_INTERP_HYPER);
    if (!scaled) return PANGU_NOMEM;
    for (size_t i = 0; i < G_N_ELEMENTS(quality); ++i) {
      if (i > 1 && !strcmp(first,quality[i])) continue;
      if (pangu_core_is_cancelled(owner)) { g_object_unref(scaled); return PANGU_CANCELLED; }
      gchar *bytes = NULL;
      gsize n = 0;
      gboolean ok = i ? gdk_pixbuf_save_to_buffer(scaled, &bytes, &n, "jpeg", NULL,
                                                  "quality", quality[i], NULL)
                      : gdk_pixbuf_save_to_buffer(scaled, &bytes, &n, "png", NULL, NULL);
      if (ok && fits(limits,n)) {
        info->width = w;
        info->height = h;
        *mime = i ? MIME("image/jpeg") : MIME("image/png");
        pangu_status st = encode(bytes, n, out, len);
        g_free(bytes);
        g_object_unref(scaled);
        return st;
      }
      g_free(bytes);
    }
    g_object_unref(scaled);
    if (w == 1 && h == 1) return PANGU_TOOL_ERROR;
    info->resized = 1;
    w = MAX(1, (int)((int64_t)w * 3 / 4));
    h = MAX(1, (int)((int64_t)h * 3 / 4));
  }
}
static pangu_status prepare_info(void *ctx, pangu_core *owner, pangu_slice input,
                                 char **output, size_t *length, pangu_slice *mime,
                                 pg_image_info *info) {
  *output = NULL; *length = 0; *mime = (pangu_slice){0};
  *info = (pg_image_info){.source = detect(input)};
  if (!info->source.len) return PANGU_INVALID;
  if (pangu_core_is_cancelled(owner)) return PANGU_CANCELLED;
  profile limits = {info,2000,2000,80,4718592};
  pangu_status state = read_profile(ctx,owner,&limits);
  if (state) return state;
  GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
  if (!loader) return PANGU_NOMEM;
  g_signal_connect(loader, "size-prepared", G_CALLBACK(size_prepared), &limits);
  gboolean wrote = gdk_pixbuf_loader_write(loader, (const guchar *)input.data, input.len, NULL);
  gboolean closed = gdk_pixbuf_loader_close(loader, NULL);
  GdkPixbuf *image = wrote && closed ? gdk_pixbuf_loader_get_pixbuf(loader) : NULL;
  pangu_status st = PANGU_TOOL_ERROR;
  if (image && !info->resized && fits(&limits,input.len) && strcmp(info->source.data, "image/bmp")) {
    info->width = info->original_width;
    info->height = info->original_height;
    *mime = info->source;
    st = encode(input.data, input.len, output, length);
  } else if (image) {
    GdkPixbuf *oriented = gdk_pixbuf_apply_embedded_orientation(image);
    if (oriented) {
      if (!fits(&limits,input.len)) info->resized = 1;
      st = compress_image(oriented, owner, output, length, mime, &limits);
      g_object_unref(oriented);
    } else st = PANGU_NOMEM;
  }
  g_object_unref(loader);
  if (pangu_core_is_cancelled(owner)) st = PANGU_CANCELLED;
  if (st) { free(*output); *output = NULL; *length = 0; *mime = (pangu_slice){0}; }
  return st;
}
static pangu_status prepare(void *ctx, pangu_core *owner, pangu_slice input,
                            char **output, size_t *length, pangu_slice *mime) {
  pg_image_info info;
  return prepare_info(ctx, owner, input, output, length, mime, &info);
}
static const pg_images_service service = {prepare};
static pg_status install(pg_scope *scope, const void *cfg, size_t n) {
  (void)cfg;
  if (n) return PG_INVALID;
  static const pg_image_info_service companion = {&service, prepare_info};
  pg_status st = pg_service_register(scope, PG_NAME(PG_IMAGES_SERVICE), 1, &service, scope);
  if (st != PG_OK) return st;
  return pg_service_register(scope, PG_NAME(PG_IMAGE_INFO_SERVICE), 1, &companion, scope);
}
const pg_plugin pg_images_plugin = {1, sizeof(pg_plugin), {"pangu.images.gdk", 16}, NULL, 0, install};
