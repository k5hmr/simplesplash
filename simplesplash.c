#define _GNU_SOURCE
#include <GL/glx.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <dirent.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GIF_FRAME_DELAY 100
#define VIDEO_MAX_FRAMES 300
#define VIDEO_FPS 30

typedef struct {
  char **path;
  unsigned size;
} Paths;

typedef struct {
  SDL_Texture **texture;
  unsigned size;
} Textures;

typedef struct ViewConfig {
  int duration;
  char *base;
  SDL_Rect *rect;
} ViewConfig;

typedef struct Config {
  int view_count;
  ViewConfig **views;
} Config;

typedef struct View {
  Uint32 duration, start_time, frame_duration;
  Textures textures;
  SDL_Rect *rect;
  bool is_video, is_gif;
  char *path;
  struct View *next;
} View;

typedef struct {
  Display *x11d;
  SDL_Window *window;
  SDL_Renderer *renderer;
} Video;

typedef struct {
  SDL_Surface **surfaces;
  unsigned count;
  bool is_video;
  bool is_gif;
  char *path;
  int duration;
  SDL_Rect *rect;
  bool success;
} MediaData;

typedef struct {
  const ViewConfig *config;
  MediaData *result;
} ThreadData;

static void Quit(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  exit(1);
}

static char *strdup_safe(const char *s) {
  size_t n = strlen(s) + 1;
  char *d = malloc(n);
  memcpy(d, s, n);
  return d;
}

static bool has_ext(const char *fn, const char *ext) {
  const char *e = strrchr(fn, '.');
  return e && strcasecmp(e, ext) == 0;
}
static bool is_video(const char *fn) {
  const char *exts[] = {".mp4", ".webm", ".mkv", ".avi", ".mov", NULL};
  for (int i = 0; exts[i]; i++)
    if (has_ext(fn, exts[i]))
      return true;
  return false;
}
static bool is_gif(const char *fn) { return has_ext(fn, ".gif"); }
static bool is_image(const char *fn) {
  const char *exts[] = {".png",  ".jpg",  ".jpeg", ".bmp",
                        ".tiff", ".webp", ".tga",  NULL};
  for (int i = 0; exts[i]; i++)
    if (has_ext(fn, exts[i]))
      return true;
  return false;
}

static char **collect_media(const char *base, int *out_count) {
  struct stat st;
  if (stat(base, &st) == 0 && S_ISREG(st.st_mode)) {
    char **a = malloc(sizeof(char *));
    a[0] = strdup_safe(base);
    *out_count = 1;
    return a;
  }
  DIR *d = opendir(base);
  if (!d)
    Quit("Failed to open '%s'\n", base);
  char **a = NULL;
  int cap = 0, cnt = 0;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.')
      continue;
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", base, e->d_name);
    if (is_video(e->d_name) || is_gif(e->d_name) || is_image(e->d_name)) {
      if (cnt == cap) {
        cap = cap ? cap * 2 : 8;
        a = realloc(a, cap * sizeof(*a));
      }
      a[cnt++] = strdup_safe(path);
    }
  }
  closedir(d);
  *out_count = cnt;
  return a;
}

static int load_gif_surfaces(const char *p, SDL_Surface ***out) {
  IMG_Animation *anim = IMG_LoadAnimation(p);
  if (!anim) {
    SDL_Surface *s = IMG_Load(p);
    if (!s)
      return 0;
    *out = malloc(sizeof(SDL_Surface *));
    (*out)[0] = s;
    return 1;
  }
  *out = malloc(anim->count * sizeof(SDL_Surface *));
  for (int i = 0; i < anim->count; i++) {
    (*out)[i] = SDL_ConvertSurface(anim->frames[i], anim->frames[i]->format, 0);
  }
  int count = anim->count;
  IMG_FreeAnimation(anim);
  return count;
}

static int load_video_surfaces(const char *p, SDL_Surface ***out) {
  avformat_network_init();
  AVFormatContext *fmt = NULL;
  if (avformat_open_input(&fmt, p, NULL, NULL) < 0)
    return 0;
  if (avformat_find_stream_info(fmt, NULL) < 0) {
    avformat_close_input(&fmt);
    return 0;
  }
  int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
  if (vs < 0) {
    avformat_close_input(&fmt);
    return 0;
  }
  AVCodecParameters *cp = fmt->streams[vs]->codecpar;
  const AVCodec *codec = avcodec_find_decoder(cp->codec_id);
  AVCodecContext *dec = avcodec_alloc_context3(codec);
  avcodec_parameters_to_context(dec, cp);
  avcodec_open2(dec, codec, NULL);
  AVFrame *frm = av_frame_alloc(), *rgb = av_frame_alloc();
  struct SwsContext *sws = NULL;
  *out = calloc(VIDEO_MAX_FRAMES, sizeof(SDL_Surface *));
  int cnt = 0;
  AVPacket pkt;
  av_init_packet(&pkt);
  while (av_read_frame(fmt, &pkt) >= 0 && cnt < VIDEO_MAX_FRAMES) {
    if (pkt.stream_index == vs && avcodec_send_packet(dec, &pkt) >= 0 &&
        avcodec_receive_frame(dec, frm) == 0) {
      if (!sws)
        sws = sws_getContext(frm->width, frm->height, dec->pix_fmt, frm->width,
                             frm->height, AV_PIX_FMT_RGB24, SWS_BILINEAR, NULL,
                             NULL, NULL);
      int bs = av_image_get_buffer_size(AV_PIX_FMT_RGB24, frm->width,
                                        frm->height, 1);
      uint8_t *buf = av_malloc(bs);
      av_image_fill_arrays(rgb->data, rgb->linesize, buf, AV_PIX_FMT_RGB24,
                           frm->width, frm->height, 1);
      sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0,
                frm->height, rgb->data, rgb->linesize);
      SDL_Surface *surf = SDL_CreateRGBSurfaceFrom(
          buf, frm->width, frm->height, 24, rgb->linesize[0], 0x0000FF,
          0x00FF00, 0xFF0000, 0);
      if (surf) {
        (*out)[cnt++] = SDL_ConvertSurface(surf, surf->format, 0);
        SDL_FreeSurface(surf);
      }
      av_free(buf);
    }
    av_packet_unref(&pkt);
  }
  if (sws)
    sws_freeContext(sws);
  av_frame_free(&frm);
  av_frame_free(&rgb);
  avcodec_free_context(&dec);
  avformat_close_input(&fmt);
  return cnt;
}

static void *LoadMediaThread(void *arg) {
  ThreadData *data = arg;
  const ViewConfig *cfg = data->config;
  MediaData *res = data->result;

  memset(res, 0, sizeof(*res));
  res->duration = cfg->duration;
  res->rect = cfg->rect;

  int n;
  char **arr = collect_media(cfg->base, &n);
  if (n > 0) {
    const char *f = arr[0];
    res->path = strdup_safe(f);
    if (is_video(f)) {
      res->is_video = true;
      res->count = load_video_surfaces(f, &res->surfaces);
    } else if (is_gif(f)) {
      res->is_gif = true;
      res->count = load_gif_surfaces(f, &res->surfaces);
    } else {
      SDL_Surface *s = IMG_Load(f);
      if (s) {
        res->surfaces = malloc(sizeof(SDL_Surface *));
        res->surfaces[0] = s;
        res->count = 1;
      }
    }
    if (res->count > 0)
      res->success = true;
  }

  for (int i = 0; i < n; i++)
    free(arr[i]);
  free(arr);
  return NULL;
}

static View *MediaDataToView(MediaData *d, Video *vid) {
  if (!d->success)
    return NULL;
  View *v = calloc(1, sizeof(*v));
  v->duration = d->duration > 0 ? d->duration * 1000 : 3000;
  v->rect = d->rect;
  v->start_time = SDL_GetTicks();
  v->is_video = d->is_video;
  v->is_gif = d->is_gif;
  v->path = d->path;

  if (d->count > 0) {
    v->textures.texture = malloc(d->count * sizeof(SDL_Texture *));
    v->textures.size = 0;
    for (unsigned i = 0; i < d->count; i++) {
      SDL_Texture *t =
          SDL_CreateTextureFromSurface(vid->renderer, d->surfaces[i]);
      SDL_FreeSurface(d->surfaces[i]);
      if (t)
        v->textures.texture[v->textures.size++] = t;
    }
    v->frame_duration =
        v->textures.size ? v->duration / v->textures.size : v->duration;
  }
  free(d->surfaces);
  return v;
}

static void DestroyTextures(Textures *t) {
  if (!t->texture)
    return;
  for (unsigned i = 0; i < t->size; i++)
    SDL_DestroyTexture(t->texture[i]);
  free(t->texture);
}

static Window CreateDesktop(Display *dpy) {
  Window root = RootWindow(dpy, DefaultScreen(dpy));
  int w = DisplayWidth(dpy, 0), h = DisplayHeight(dpy, 0);
  int attribs[] = {GLX_RGBA, GLX_DEPTH_SIZE, 24, GLX_DOUBLEBUFFER, None};
  XVisualInfo *vi = glXChooseVisual(dpy, 0, attribs);
  if (!vi)
    Quit("No visual\n");
  Colormap cmap = XCreateColormap(dpy, root, vi->visual, AllocNone);
  XSetWindowAttributes swa = {
      .colormap = cmap, .override_redirect = True, .border_pixel = 0};
  Window win = XCreateWindow(
      dpy, root, 0, 0, w, h, 0, vi->depth, InputOutput, vi->visual,
      CWColormap | CWOverrideRedirect | CWBorderPixel, &swa);
  Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False),
       spl = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_SPLASH", False),
       state = XInternAtom(dpy, "_NET_WM_STATE", False),
       above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
  XChangeProperty(dpy, win, type, XA_ATOM, 32, PropModeReplace,
                  (unsigned char *)&spl, 1);
  XChangeProperty(dpy, win, state, XA_ATOM, 32, PropModeAppend,
                  (unsigned char *)&above, 1);
  XMapWindow(dpy, win);
  XRaiseWindow(dpy, win);
  XSync(dpy, False);
  return win;
}

static Video Setup(void) {
  Video v;
  v.x11d = XOpenDisplay(NULL);
  if (!v.x11d)
    Quit("XOpenDisplay failed\n");
  Window xw = CreateDesktop(v.x11d);
  SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER);
  IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG | IMG_INIT_TIF | IMG_INIT_WEBP);
  v.window = SDL_CreateWindowFrom((void *)xw);
  v.renderer = SDL_CreateRenderer(
      v.window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
  return v;
}

static void Teardown(Video *v) {
  SDL_DestroyRenderer(v->renderer);
  SDL_DestroyWindow(v->window);
  XCloseDisplay(v->x11d);
  IMG_Quit();
  SDL_Quit();
}

static View *Push(View *list, View *v) {
  if (v) {
    v->next = list;
    return v;
  }
  return list;
}

static void Cleanup(View *list) {
  while (list) {
    DestroyTextures(&list->textures);
    free(list->path);
    free(list->rect);
    View *n = list->next;
    free(list);
    list = n;
  }
}

static View *Load(int cnt, ViewConfig **cfg, Video *vid) {
  pthread_t *threads = malloc(cnt * sizeof(pthread_t));
  ThreadData *td = malloc(cnt * sizeof(ThreadData));
  MediaData *md = malloc(cnt * sizeof(MediaData));

  for (int i = 0; i < cnt; i++) {
    td[i].config = cfg[i];
    td[i].result = &md[i];
    pthread_create(&threads[i], NULL, LoadMediaThread, &td[i]);
  }
  for (int i = 0; i < cnt; i++)
    pthread_join(threads[i], NULL);

  View *list = NULL;
  for (int i = 0; i < cnt; i++)
    list = Push(list, MediaDataToView(&md[i], vid));

  Uint32 now = SDL_GetTicks();
  for (View *v = list; v; v = v->next)
    v->start_time = now;

  free(threads);
  free(td);
  free(md);
  return list;
}

static Config Parse(int argc, char **argv) {
  Config c = {0};
  int off = 1;
  int args = argc - off;
  if (args < 2)
    Quit("Usage: %s PATH DURATION [X Y W H]...\n", argv[0]);

  if (args == 2) {
    c.view_count = 1;
    c.views = malloc(sizeof(void *));
    ViewConfig *v = malloc(sizeof(*v));
    v->base = argv[off];
    v->duration = atoi(argv[off + 1]) > 0 ? atoi(argv[off + 1]) : 3;
    v->rect = NULL;
    c.views[0] = v;
  } else if (args % 6 == 0) {
    c.view_count = args / 6;
    c.views = malloc(c.view_count * sizeof(void *));
    for (int i = 0; i < c.view_count; i++) {
      ViewConfig *v = malloc(sizeof(*v));
      int idx = off + i * 6;
      v->base = argv[idx];
      v->duration = atoi(argv[idx + 1]) > 0 ? atoi(argv[idx + 1]) : 3;
      v->rect = malloc(sizeof(SDL_Rect));
      v->rect->x = atoi(argv[idx + 2]);
      v->rect->y = atoi(argv[idx + 3]);
      v->rect->w = atoi(argv[idx + 4]);
      v->rect->h = atoi(argv[idx + 5]);
      c.views[i] = v;
    }
  } else {
    Quit("Usage: %s PATH DURATION [X Y W H]...\n", argv[0]);
  }
  return c;
}

static bool expired(View *v) {
  return SDL_GetTicks() - v->start_time >= v->duration;
}

static void Render(View *v, SDL_Renderer *r) {
  if (v->textures.size == 0)
    return;
  if (v->is_video || v->is_gif) {
    Uint32 dt = SDL_GetTicks() - v->start_time;
    unsigned idx = (v->textures.size > 0)
                       ? (dt / v->frame_duration) % v->textures.size
                       : 0;
    SDL_RenderCopy(r, v->textures.texture[idx], NULL, v->rect);
  } else {
    SDL_RenderCopy(r, v->textures.texture[0], NULL, v->rect);
  }
}

int main(int argc, char **argv) {
  Config cfg = Parse(argc, argv);
  Video vid = Setup();
  View *views = Load(cfg.view_count, cfg.views, &vid);

  bool done = false;
  while (!done) {
    SDL_Event e;
    while (SDL_PollEvent(&e))
      if (e.type == SDL_QUIT) {
        done = true;
        break;
      }
    SDL_SetRenderDrawColor(vid.renderer, 0, 0, 0, 255);
    SDL_RenderClear(vid.renderer);
    done = true;
    for (View *v = views; v; v = v->next) {
      if (!expired(v)) {
        Render(v, vid.renderer);
        done = false;
      }
    }
    SDL_RenderPresent(vid.renderer);
    SDL_Delay(16);
  }

  Cleanup(views);
  Teardown(&vid);
  return 0;
}
