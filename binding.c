#include <assert.h>
#include <bare/module.h>
#include <js.h>

#include "buffer.h"
#include "gif.h"
#include "quantize.h"

typedef struct {
  const uint8_t *data;
  size_t len;
  size_t offset;
} bare_gif_reader_t;

typedef struct {
  bare_gif_reader_t reader;

  GifFileType *file;

  int duration;
  int timestamp;
  int count;
  int transparent;

  uint64_t pixels;
  int64_t max_pixels;

  GIFDisposeMethod dispose;

  GIFRect rect;

  GIFPicture frame;
  GIFPicture current;
  GIFPicture previous;

  GIFPicture pending;
  int pending_timestamp;
  bool has_pending;

  bool done;
} bare_gif_decoder_t;

static inline size_t
bare_gif__typedarray_element_size(js_typedarray_type_t type) {
  switch (type) {
  case js_int8array:
  case js_uint8array:
  case js_uint8clampedarray:
    return 1;
  case js_int16array:
  case js_uint16array:
  case js_float16array:
    return 2;
  case js_int32array:
  case js_uint32array:
  case js_float32array:
    return 4;
  case js_float64array:
  case js_bigint64array:
  case js_biguint64array:
    return 8;
  }

  return 0;
}

static inline void
bare_gif__get_bytes(js_env_t *env, js_value_t *value, uint8_t **data, size_t *len) {
  int err;

  js_typedarray_type_t type;
  err = js_get_typedarray_info(env, value, &type, (void **) data, len, NULL, NULL);
  assert(err == 0);

  *len *= bare_gif__typedarray_element_size(type);
}

static void
bare_gif__on_finalize(js_env_t *env, void *data, void *finalize_hint) {
  free(data);
}

static int
bare_gif__on_read(GifFileType *gif, GifByteType *data, int len) {
  bare_gif_reader_t *reader = gif->UserData;

  if (reader->offset + len <= reader->len) {
    memcpy(data, reader->data + reader->offset, len);

    reader->offset += len;

    return len;
  } else {
    return 0;
  }
}

static int
bare_gif__on_write(GifFileType *gif, const GifByteType *data, int len) {
  GIFBuffer *buffer = gif->UserData;

  return GIFBufferWrite(buffer, data, len) ? len : 0;
}

static inline int
bare_gif__decoder_init(js_env_t *env, bare_gif_decoder_t *decoder, const uint8_t *data, size_t len, int64_t max_pixels) {
  int err;

  decoder->reader = (bare_gif_reader_t) {data, len, 0};

  GifFileType *file = DGifOpen(&decoder->reader, bare_gif__on_read, &err);

  if (file == NULL) {
    err = js_throw_error(env, NULL, GIFGetError(file, err));
    assert(err == 0);

    return -1;
  }

  decoder->file = file;
  decoder->duration = 0;
  decoder->timestamp = 0;
  decoder->count = 0;
  decoder->transparent = GIF_INDEX_INVALID;
  decoder->pixels = 0;
  decoder->max_pixels = max_pixels;
  decoder->dispose = GIF_DISPOSE_NONE;
  decoder->has_pending = false;
  decoder->pending_timestamp = 0;
  decoder->done = false;

  err = GIFPictureInit(&decoder->frame);
  assert(err == 1);

  err = GIFPictureInit(&decoder->current);
  assert(err == 1);

  err = GIFPictureInit(&decoder->previous);
  assert(err == 1);

  err = GIFPictureInit(&decoder->pending);
  assert(err == 1);

  return 0;
}

static inline void
bare_gif__decoder_destroy(js_env_t *env, bare_gif_decoder_t *decoder) {
  int err;

  err = DGifCloseFile(decoder->file, &err);
  assert(err == GIF_OK);

  GIFPictureFree(&decoder->frame);
  GIFPictureFree(&decoder->current);
  GIFPictureFree(&decoder->previous);
  GIFPictureFree(&decoder->pending);
}

static inline int
bare_gif__decoder_read_frame(js_env_t *env, bare_gif_decoder_t *decoder, GIFPicture *picture, int *timestamp) {
  int err;

  GifFileType *file = decoder->file;

  if (decoder->done) return 0;

  while (!decoder->done) {
    GifRecordType type;

    if (DGifGetRecordType(file, &type) == GIF_ERROR) goto err;

    switch (type) {
    case IMAGE_DESC_RECORD_TYPE: {
      GifImageDesc *const image = &file->Image;

      err = DGifGetImageDesc(file);
      if (err == GIF_ERROR) goto err;

      if (decoder->count == 0) {
        if (file->SWidth == 0 || file->SHeight == 0) {
          image->Left = 0;
          image->Top = 0;

          file->SWidth = image->Width;
          file->SHeight = image->Height;

          if (file->SWidth <= 0 || file->SHeight <= 0) {
            file->Error = D_GIF_ERR_IMAGE_DEFECT;
            goto err;
          }
        }

        decoder->frame.width = file->SWidth;
        decoder->frame.height = file->SHeight;

        if ((uint64_t) file->SWidth * file->SHeight > GIF_MAX_FRAME_PIXELS) {
          err = js_throw_error(env, NULL, "GIF dimensions exceed maximum");
          assert(err == 0);

          return -1;
        }

        err = GIFPictureAlloc(&decoder->frame);
        if (err != 1) {
          file->Error = D_GIF_ERR_NOT_ENOUGH_MEM;
          goto err;
        }

        GIFPictureClear(&decoder->frame, NULL);

        err = GIFPictureCopy(&decoder->frame, &decoder->current);
        if (err != 1) {
          file->Error = D_GIF_ERR_NOT_ENOUGH_MEM;
          goto err;
        }

        err = GIFPictureCopy(&decoder->frame, &decoder->previous);
        if (err != 1) {
          file->Error = D_GIF_ERR_NOT_ENOUGH_MEM;
          goto err;
        }
      }

      if (image->Width == 0 || image->Height == 0) {
        image->Width = file->SWidth;
        image->Height = file->SHeight;
      }

      err = GIFReadFrame(file, decoder->transparent, &decoder->rect, &decoder->frame);
      if (err != 1) goto err;

      GIFBlendFrames(&decoder->frame, &decoder->rect, &decoder->current);

      if (timestamp) *timestamp = decoder->timestamp;

      decoder->pixels += (uint64_t) decoder->current.width * decoder->current.height;

      if (decoder->max_pixels > 0 && decoder->pixels > (uint64_t) decoder->max_pixels) {
        err = js_throw_error(env, NULL, "GIF exceeds maximum decoded size");
        assert(err == 0);

        return -1;
      }

      err = GIFPictureCopy(&decoder->current, picture);
      if (err != 1) {
        file->Error = D_GIF_ERR_NOT_ENOUGH_MEM;
        goto err;
      }

      decoder->count++;

      GIFDisposeFrame(decoder->dispose, &decoder->rect, &decoder->previous, &decoder->current);

      GIFCopyPixels(&decoder->current, &decoder->previous);

      if (decoder->duration <= 10) decoder->duration = 100;

      decoder->timestamp += decoder->duration;

      decoder->dispose = GIF_DISPOSE_NONE;
      decoder->duration = 0;
      decoder->transparent = GIF_INDEX_INVALID;

      return 1;
    }
    case EXTENSION_RECORD_TYPE: {
      int extension;
      GifByteType *data = NULL;

      err = DGifGetExtension(file, &extension, &data);
      if (err == GIF_ERROR) goto err;

      if (data == NULL) continue;

      if (extension == GRAPHICS_EXT_FUNC_CODE) {
        err = GIFReadGraphicsExtension(data, &decoder->duration, &decoder->dispose, &decoder->transparent);
        if (err != 1) {
          file->Error = D_GIF_ERR_IMAGE_DEFECT;
          goto err;
        }
      }

      while (data) {
        err = DGifGetExtensionNext(file, &data);
        if (err == GIF_ERROR) goto err;
      }

      break;
    }
    case TERMINATE_RECORD_TYPE: {
      decoder->done = true;

      return 0;
    }
    default: {
      break;
    }
    }
  }

err:
  err = js_throw_error(env, NULL, GIFGetError(file, err));
  assert(err == 0);

  return -1;
}

static js_value_t *
bare_gif_decode(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  uint8_t *gif;
  size_t len;
  bare_gif__get_bytes(env, argv[0], &gif, &len);

  bare_gif_decoder_t decoder;
  err = bare_gif__decoder_init(env, &decoder, gif, len, 0);
  if (err < 0) return NULL;

  GIFPicture picture;
  err = GIFPictureInit(&picture);
  assert(err == 1);

  err = bare_gif__decoder_read_frame(env, &decoder, &picture, NULL);

  if (err < 0) {
    bare_gif__decoder_destroy(env, &decoder);

    return NULL;
  }

  int width = picture.width;
  int height = picture.height;
  uint32_t *rgba = picture.rgba;

  js_value_t *result;
  err = js_create_object(env, &result);
  assert(err == 0);

#define V(n) \
  { \
    js_value_t *val; \
    err = js_create_int64(env, n, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, result, #n, val); \
    assert(err == 0); \
  }

  V(width);
  V(height);
#undef V

  len = width * height * 4;

  js_value_t *buffer;
  err = js_create_external_arraybuffer(env, rgba, len, bare_gif__on_finalize, NULL, &buffer);
  assert(err == 0);

  err = js_set_named_property(env, result, "data", buffer);
  assert(err == 0);

  bare_gif__decoder_destroy(env, &decoder);

  return result;
}

static void
bare_gif__on_finalize_decoder(js_env_t *env, void *data, void *finalize_hint) {
  bare_gif_decoder_t *decoder = (bare_gif_decoder_t *) data;

  bare_gif__decoder_destroy(env, decoder);

  free(decoder);
}

static js_value_t *
bare_gif_animated_decoder_init(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 2;
  js_value_t *argv[2];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 2);

  uint8_t *gif;
  size_t len;
  bare_gif__get_bytes(env, argv[0], &gif, &len);

  int64_t max_pixels = 0;
  err = js_get_value_int64(env, argv[1], &max_pixels);
  assert(err == 0);

  bare_gif_decoder_t *decoder = malloc(sizeof(bare_gif_decoder_t));
  assert(decoder != NULL);

  err = bare_gif__decoder_init(env, decoder, gif, len, max_pixels);

  if (err < 0) {
    free(decoder);

    return NULL;
  }

  // The canvas size is only known once a frame has been read, as a screen
  // descriptor of 0x0 adopts the size of the first frame.
  err = bare_gif__decoder_read_frame(env, decoder, &decoder->pending, &decoder->pending_timestamp);

  if (err < 0) {
    bare_gif__decoder_destroy(env, decoder);

    free(decoder);

    return NULL;
  }

  decoder->has_pending = err == 1;

  js_value_t *result;
  err = js_create_external(env, (void *) decoder, bare_gif__on_finalize_decoder, NULL, &result);
  assert(err == 0);

  return result;
}

static js_value_t *
bare_gif_animated_decoder_get_info(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  bare_gif_decoder_t *decoder;
  err = js_get_value_external(env, argv[0], (void **) &decoder);
  assert(err == 0);

  int width = decoder->frame.width;
  int height = decoder->frame.height;

  js_value_t *result;
  err = js_create_object(env, &result);
  assert(err == 0);

#define V(n) \
  { \
    js_value_t *val; \
    err = js_create_int64(env, n, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, result, #n, val); \
    assert(err == 0); \
  }

  V(width);
  V(height);
#undef V

  return result;
}

static js_value_t *
bare_gif_animated_decoder_get_next_frame(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 2;
  js_value_t *argv[2];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 2);

  bare_gif_decoder_t *decoder;
  err = js_get_value_external(env, argv[0], (void **) &decoder);
  assert(err == 0);

  // The data of a typed array is only guaranteed to stay at the same address
  // and length for the duration of a call, as the buffer may be resized or
  // detached in between, so the reader is pointed at it again.
  uint8_t *data;
  bare_gif__get_bytes(env, argv[1], &data, &decoder->reader.len);

  decoder->reader.data = data;

  if (decoder->reader.offset > decoder->reader.len) {
    err = js_throw_error(env, NULL, "GIF data shrank during decoding");
    assert(err == 0);

    return NULL;
  }

  GIFPicture picture;
  int timestamp;

  if (decoder->has_pending) {
    picture = decoder->pending;
    timestamp = decoder->pending_timestamp;

    decoder->has_pending = false;
    decoder->pending.rgba = NULL;
  } else {
    err = GIFPictureInit(&picture);
    assert(err == 1);

    err = bare_gif__decoder_read_frame(env, decoder, &picture, &timestamp);

    if (err < 0) return NULL;

    if (err == 0) {
      js_value_t *result;
      err = js_get_null(env, &result);
      assert(err == 0);

      return result;
    }
  }

  js_value_t *result;
  err = js_create_object(env, &result);
  assert(err == 0);

  js_value_t *value;
  err = js_create_int64(env, timestamp, &value);
  assert(err == 0);

  err = js_set_named_property(env, result, "timestamp", value);
  assert(err == 0);

  js_value_t *buffer;
  err = js_create_external_arraybuffer(env, picture.rgba, (size_t) picture.width * picture.height * 4, bare_gif__on_finalize, NULL, &buffer);
  assert(err == 0);

  err = js_set_named_property(env, result, "data", buffer);
  assert(err == 0);

  return result;
}

typedef struct {
  GIFBuffer buffer;

  GifFileType *file;

  int width;
  int height;

  GIFQuantized pending;
  int64_t pending_timestamp;
  bool has_pending;

  int delay;
} bare_gif_encoder_t;

static inline bool
bare_gif__is_valid_canvas(int64_t width, int64_t height) {
  return width > 0 && height > 0 && width <= GIF_MAX_DIMENSION && height <= GIF_MAX_DIMENSION && (uint64_t) width * height <= GIF_MAX_FRAME_PIXELS;
}

static inline bool
bare_gif__is_valid_color_count(int64_t colors) {
  return colors >= GIF_MIN_COLORS && colors <= GIF_MAX_COLORS;
}

static inline int
bare_gif__get_pixels(js_env_t *env, js_value_t *value, int width, int height, uint8_t **data) {
  int err;

  size_t len;
  bare_gif__get_bytes(env, value, data, &len);

  if (len < (size_t) width * height * 4) {
    err = js_throw_error(env, NULL, "Image data is shorter than its dimensions");
    assert(err == 0);

    return -1;
  }

  return 0;
}

static inline int
bare_gif__quantize_view(
  const uint8_t *data,
  int width,
  int height,
  int colors,
  GIFQuantized *const quantized
) {
  const size_t pixels = (size_t) width * (size_t) height;

  uint32_t *aligned = NULL;

  if (((uintptr_t) data & (sizeof(uint32_t) - 1)) != 0) {
    aligned = malloc(pixels * sizeof(uint32_t));

    if (aligned == NULL) return 0;

    memcpy(aligned, data, pixels * sizeof(uint32_t));
  }

  const GIFPicture picture = {width, height, aligned ? aligned : (uint32_t *) data, width};

  const int ok = GIFQuantize(&picture, colors, quantized);

  free(aligned);

  return ok;
}

static js_value_t *
bare_gif_encode(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 4;
  js_value_t *argv[4];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 4);

  int64_t width;
  err = js_get_value_int64(env, argv[1], &width);
  assert(err == 0);

  int64_t height;
  err = js_get_value_int64(env, argv[2], &height);
  assert(err == 0);

  int64_t colors;
  err = js_get_value_int64(env, argv[3], &colors);
  assert(err == 0);

  if (!bare_gif__is_valid_canvas(width, height)) {
    err = js_throw_error(env, NULL, "Invalid GIF dimensions");
    assert(err == 0);

    return NULL;
  }

  if (!bare_gif__is_valid_color_count(colors)) {
    err = js_throw_error(env, NULL, "Invalid GIF color count");
    assert(err == 0);

    return NULL;
  }

  uint8_t *data;
  err = bare_gif__get_pixels(env, argv[0], (int) width, (int) height, &data);
  if (err < 0) return NULL;

  GIFQuantized quantized;

  if (bare_gif__quantize_view(data, (int) width, (int) height, (int) colors, &quantized) != 1) {
    err = js_throw_error(env, NULL, "Out of memory");
    assert(err == 0);

    return NULL;
  }

  GIFBuffer buffer;
  GIFBufferInit(&buffer);

  GifFileType *file = EGifOpen(&buffer, bare_gif__on_write, &err);

  if (file == NULL) goto err;

  EGifSetGifVersion(file, true);

  err = EGifPutScreenDesc(
    file,
    (int) width,
    (int) height,
    GIF_COLOR_RESOLUTION,
    GIF_BACKGROUND_INDEX,
    quantized.map
  );

  if (err == GIF_ERROR) goto err;

  const int written = GIFWriteFrame(
    file,
    quantized.indices,
    (int) width,
    (int) height,
    0,
    quantized.transparent,
    DISPOSAL_UNSPECIFIED,
    NULL
  );

  if (written != 1) goto err;

  if (EGifCloseFile(file, &err) == GIF_ERROR) {
    file = NULL;

    goto err;
  }

  GIFQuantizedFree(&quantized);

  if (buffer.failed) {
    GIFBufferFree(&buffer);

    err = js_throw_error(env, NULL, "Encoded image could not be buffered");
    assert(err == 0);

    return NULL;
  }

  js_value_t *result;
  err = js_create_external_arraybuffer(
    env,
    buffer.data,
    buffer.len,
    bare_gif__on_finalize,
    NULL,
    &result
  );
  assert(err == 0);

  return result;

err: {
  const char *message = GIFGetError(file, err);

  if (file) EGifCloseFile(file, &err);

  GIFQuantizedFree(&quantized);
  GIFBufferFree(&buffer);

  err = js_throw_error(env, NULL, message);
  assert(err == 0);

  return NULL;
}
}

static inline void
bare_gif__encoder_drop_pending(bare_gif_encoder_t *encoder) {
  GIFQuantizedFree(&encoder->pending);

  encoder->has_pending = false;
}

static inline int
bare_gif__encoder_flush_pending(bare_gif_encoder_t *encoder, int delay) {
  if (!encoder->has_pending) return 1;

  const int ok = GIFWriteFrame(
    encoder->file,
    encoder->pending.indices,
    encoder->width,
    encoder->height,
    delay,
    encoder->pending.transparent,
    DISPOSE_BACKGROUND,
    encoder->pending.map
  );

  bare_gif__encoder_drop_pending(encoder);

  return ok;
}

static inline void
bare_gif__encoder_release(bare_gif_encoder_t *encoder) {
  int err;

  if (encoder->file) {
    EGifCloseFile(encoder->file, &err);

    encoder->file = NULL;
  }

  bare_gif__encoder_drop_pending(encoder);

  GIFBufferFree(&encoder->buffer);
}

static void
bare_gif__on_finalize_encoder(js_env_t *env, void *data, void *finalize_hint) {
  bare_gif_encoder_t *encoder = (bare_gif_encoder_t *) data;

  bare_gif__encoder_release(encoder);

  free(encoder);
}

static js_value_t *
bare_gif_animated_encoder_init(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 3;
  js_value_t *argv[3];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 3);

  int64_t width;
  err = js_get_value_int64(env, argv[0], &width);
  assert(err == 0);

  int64_t height;
  err = js_get_value_int64(env, argv[1], &height);
  assert(err == 0);

  int64_t loops;
  err = js_get_value_int64(env, argv[2], &loops);
  assert(err == 0);

  if (!bare_gif__is_valid_canvas(width, height)) {
    err = js_throw_error(env, NULL, "Invalid GIF dimensions");
    assert(err == 0);

    return NULL;
  }

  if (loops < 0 || loops > GIF_MAX_LOOPS) {
    err = js_throw_error(env, NULL, "Invalid GIF loop count");
    assert(err == 0);

    return NULL;
  }

  bare_gif_encoder_t *encoder = malloc(sizeof(bare_gif_encoder_t));
  assert(encoder != NULL);

  memset(encoder, 0, sizeof(*encoder));

  encoder->width = (int) width;
  encoder->height = (int) height;
  encoder->pending.transparent = GIF_INDEX_INVALID;

  GIFBufferInit(&encoder->buffer);

  encoder->file = EGifOpen(&encoder->buffer, bare_gif__on_write, &err);

  if (encoder->file == NULL) goto err;

  EGifSetGifVersion(encoder->file, true);

  ColorMapObject *global = GifMakeMapObject(GIF_MIN_COLORS, NULL);

  if (global == NULL) {
    bare_gif__encoder_release(encoder);

    free(encoder);

    err = js_throw_error(env, NULL, "Out of memory");
    assert(err == 0);

    return NULL;
  }

  const int described = EGifPutScreenDesc(
    encoder->file,
    encoder->width,
    encoder->height,
    GIF_COLOR_RESOLUTION,
    GIF_BACKGROUND_INDEX,
    global
  );

  const int ok = described != GIF_ERROR && GIFWriteLoop(encoder->file, (int) loops) == 1;

  GifFreeMapObject(global);

  if (!ok) goto err;

  js_value_t *result;
  err = js_create_external(env, (void *) encoder, bare_gif__on_finalize_encoder, NULL, &result);
  assert(err == 0);

  return result;

err: {
  const char *message = GIFGetError(encoder->file, err);

  if (encoder->file) EGifCloseFile(encoder->file, &err);

  GIFBufferFree(&encoder->buffer);

  free(encoder);

  err = js_throw_error(env, NULL, message);
  assert(err == 0);

  return NULL;
}
}

static js_value_t *
bare_gif_animated_encoder_add_frame(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 4;
  js_value_t *argv[4];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 4);

  bare_gif_encoder_t *encoder;
  err = js_get_value_external(env, argv[0], (void **) &encoder);
  assert(err == 0);

  int64_t colors;
  err = js_get_value_int64(env, argv[2], &colors);
  assert(err == 0);

  int64_t timestamp;
  err = js_get_value_int64(env, argv[3], &timestamp);
  assert(err == 0);

  if (encoder->file == NULL) {
    err = js_throw_error(env, NULL, "Encoder is no longer open");
    assert(err == 0);

    return NULL;
  }

  if (!bare_gif__is_valid_color_count(colors)) {
    err = js_throw_error(env, NULL, "Invalid GIF color count");
    assert(err == 0);

    return NULL;
  }

  uint8_t *data;
  err = bare_gif__get_pixels(env, argv[1], encoder->width, encoder->height, &data);
  if (err < 0) return NULL;

  GIFQuantized quantized;

  const int quantized_ok = bare_gif__quantize_view(
    data,
    encoder->width,
    encoder->height,
    (int) colors,
    &quantized
  );

  if (quantized_ok != 1) {
    err = js_throw_error(env, NULL, "Out of memory");
    assert(err == 0);

    return NULL;
  }

  if (encoder->has_pending) {
    int64_t delay = (timestamp + 5) / 10 - (encoder->pending_timestamp + 5) / 10;

    if (delay < 1) delay = 1;
    if (delay > GIF_MAX_DELAY) delay = GIF_MAX_DELAY;

    encoder->delay = (int) delay;

    if (bare_gif__encoder_flush_pending(encoder, encoder->delay) != 1) {
      GIFQuantizedFree(&quantized);

      err = js_throw_error(env, NULL, GIFGetError(encoder->file, 0));
      assert(err == 0);

      return NULL;
    }
  }

  encoder->pending = quantized;
  encoder->pending_timestamp = timestamp;
  encoder->has_pending = true;

  return NULL;
}

static js_value_t *
bare_gif_animated_encoder_assemble(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  bare_gif_encoder_t *encoder;
  err = js_get_value_external(env, argv[0], (void **) &encoder);
  assert(err == 0);

  if (encoder->file == NULL) {
    err = js_throw_error(env, NULL, "Encoder is no longer open");
    assert(err == 0);

    return NULL;
  }

  const int delay = encoder->delay > 0 ? encoder->delay : GIF_DEFAULT_DELAY;

  const int ok = bare_gif__encoder_flush_pending(encoder, delay);

  GifFileType *file = encoder->file;

  const char *message = ok ? NULL : GIFGetError(file, 0);

  encoder->file = NULL;

  if (EGifCloseFile(file, &err) == GIF_ERROR && message == NULL) {
    message = GIFGetError(NULL, err);
  }

  if (message != NULL) {
    GIFBufferFree(&encoder->buffer);

    err = js_throw_error(env, NULL, message);
    assert(err == 0);

    return NULL;
  }

  if (encoder->buffer.failed) {
    GIFBufferFree(&encoder->buffer);

    err = js_throw_error(env, NULL, "Encoded animation could not be buffered");
    assert(err == 0);

    return NULL;
  }

  js_value_t *result;
  err = js_create_external_arraybuffer(
    env,
    encoder->buffer.data,
    encoder->buffer.len,
    bare_gif__on_finalize,
    NULL,
    &result
  );
  assert(err == 0);

  GIFBufferInit(&encoder->buffer);

  return result;
}

static js_value_t *
bare_gif_animated_encoder_destroy(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  bare_gif_encoder_t *encoder;
  err = js_get_value_external(env, argv[0], (void **) &encoder);
  assert(err == 0);

  bare_gif__encoder_release(encoder);

  return NULL;
}

static js_value_t *
bare_gif_exports(js_env_t *env, js_value_t *exports) {
  int err;

#define V(name, fn) \
  { \
    js_value_t *val; \
    err = js_create_function(env, name, -1, fn, NULL, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("decode", bare_gif_decode)
  V("encode", bare_gif_encode)

  V("animatedDecoderInit", bare_gif_animated_decoder_init)
  V("animatedDecoderGetInfo", bare_gif_animated_decoder_get_info)
  V("animatedDecoderGetNextFrame", bare_gif_animated_decoder_get_next_frame)

  V("animatedEncoderInit", bare_gif_animated_encoder_init)
  V("animatedEncoderAddFrame", bare_gif_animated_encoder_add_frame)
  V("animatedEncoderAssemble", bare_gif_animated_encoder_assemble)
  V("animatedEncoderDestroy", bare_gif_animated_encoder_destroy)
#undef V

#define V(name, n) \
  { \
    js_value_t *val; \
    err = js_create_int64(env, n, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("defaultMaxPixels", GIF_DEFAULT_MAX_PIXELS)
  V("maxFramePixels", GIF_MAX_FRAME_PIXELS)
  V("maxColors", GIF_MAX_COLORS)
  V("maxDimension", GIF_MAX_DIMENSION)
  V("maxLoops", GIF_MAX_LOOPS)
#undef V

  return exports;
}

BARE_MODULE(bare_gif, bare_gif_exports)
