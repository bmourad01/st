/* See LICENSE for license details.
 *
 * Image decoding and scaling for inline images (iTerm2 protocol).
 * Decodes PNG, JPEG and WebP into premultiplied BGRA (XRender's ARGB32 on
 * little endian hosts) of the requested size.
 */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>

#include "image.h"

static uint8_t *
decodepng(const uint8_t *data, size_t len, int *w, int *h) {
  png_image img;
  uint8_t *buf;

  memset(&img, 0, sizeof(img));
  img.version = PNG_IMAGE_VERSION;
  if (!png_image_begin_read_from_memory(&img, data, len))
    return NULL;
  img.format = PNG_FORMAT_BGRA;
  if (!(buf = malloc(PNG_IMAGE_SIZE(img)))) {
    png_image_free(&img);
    return NULL;
  }
  if (!png_image_finish_read(&img, NULL, buf, 0, NULL)) {
    free(buf);
    png_image_free(&img);
    return NULL;
  }
  *w = img.width;
  *h = img.height;
  return buf;
}

struct jpegerr {
  struct jpeg_error_mgr mgr;
  jmp_buf jmp;
};

static void
jpegerrexit(j_common_ptr cinfo) {
  longjmp(((struct jpegerr *)cinfo->err)->jmp, 1);
}

static uint8_t *
decodejpeg(const uint8_t *data, size_t len, int *w, int *h) {
  struct jpeg_decompress_struct cinfo;
  struct jpegerr err;
  uint8_t *volatile buf = NULL;
  JSAMPROW row;

  cinfo.err = jpeg_std_error(&err.mgr);
  err.mgr.error_exit = jpegerrexit;
  if (setjmp(err.jmp)) {
    jpeg_destroy_decompress(&cinfo);
    free(buf);
    return NULL;
  }
  jpeg_create_decompress(&cinfo);
  jpeg_mem_src(&cinfo, (unsigned char *)data, len);
  jpeg_read_header(&cinfo, TRUE);
  cinfo.out_color_space = JCS_EXT_BGRA;
  jpeg_start_decompress(&cinfo);
  *w = cinfo.output_width;
  *h = cinfo.output_height;
  if (!(buf = malloc((size_t)*w * *h * 4)))
    longjmp(err.jmp, 1);
  while (cinfo.output_scanline < cinfo.output_height) {
    row = buf + (size_t)cinfo.output_scanline * *w * 4;
    jpeg_read_scanlines(&cinfo, &row, 1);
  }
  jpeg_finish_decompress(&cinfo);
  jpeg_destroy_decompress(&cinfo);
  return buf;
}

static uint8_t *
decodewebp(const uint8_t *data, size_t len, int *w, int *h) {
  uint8_t *p, *buf;

  if (!(p = WebPDecodeBGRA(data, len, w, h)))
    return NULL;
  /* copy into malloc'd memory, so it can be free()d */
  if ((buf = malloc((size_t)*w * *h * 4)))
    memcpy(buf, p, (size_t)*w * *h * 4);
  WebPFree(p);
  return buf;
}

/* decode an image, BGRA, not premultiplied */
uint8_t *
imgdecode(const uint8_t *data, size_t len, int *w, int *h) {
  if (len >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8))
    return decodepng(data, len, w, h);
  if (len >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff)
    return decodejpeg(data, len, w, h);
  if (len >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4))
    return decodewebp(data, len, w, h);
  return NULL;
}

/*
 * Scale (box filter, so downscaling averages all covered pixels) and
 * premultiply alpha.
 */
uint8_t *
imgscale(const uint8_t *src, int sw, int sh, int dw, int dh) {
  uint8_t *dst, *d;
  const uint8_t *s;
  int x, y, sx, sy, sx0, sx1, sy0, sy1;
  uint64_t b, g, r, a, n;

  if (!(dst = malloc((size_t)dw * dh * 4)))
    return NULL;
  for (y = 0; y < dh; y++) {
    sy0 = (int)((int64_t)y * sh / dh);
    sy1 = (int)((int64_t)(y + 1) * sh / dh);
    if (sy1 <= sy0)
      sy1 = sy0 + 1;
    for (x = 0; x < dw; x++) {
      sx0 = (int)((int64_t)x * sw / dw);
      sx1 = (int)((int64_t)(x + 1) * sw / dw);
      if (sx1 <= sx0)
        sx1 = sx0 + 1;
      b = g = r = a = n = 0;
      for (sy = sy0; sy < sy1 && sy < sh; sy++) {
        s = src + ((size_t)sy * sw + sx0) * 4;
        for (sx = sx0; sx < sx1 && sx < sw; sx++, s += 4) {
          /* accumulate premultiplied */
          b += s[0] * s[3];
          g += s[1] * s[3];
          r += s[2] * s[3];
          a += s[3];
          n++;
        }
      }
      d = dst + ((size_t)y * dw + x) * 4;
      if (!n)
        n = 1;
      d[0] = b / 255 / n;
      d[1] = g / 255 / n;
      d[2] = r / 255 / n;
      d[3] = a / n;
    }
  }
  return dst;
}
