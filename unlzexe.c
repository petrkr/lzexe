/* Linux-hosted unpacker for LZEXE 0.91 compressed executables. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HEADER = 0x1c, PRIVATE = 14 };

struct bytes {
  uint8_t *p;
  size_t n, cap;
};

static void die(const char *s) {
  fprintf(stderr, "unlzexe: %s\n", s);
  exit(1);
}
static uint16_t rd16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static void wr16(uint8_t *p, uint16_t x) {
  p[0] = x;
  p[1] = x >> 8;
}
static void grow(struct bytes *b, size_t more) {
  if (more <= b->cap - b->n)
    return;
  size_t cap = b->cap ? b->cap : 4096;
  while (more > cap - b->n)
    cap *= 2;
  uint8_t *p = realloc(b->p, cap);
  if (!p)
    die("out of memory");
  b->p = p;
  b->cap = cap;
}
static void put(struct bytes *b, uint8_t x) {
  grow(b, 1);
  b->p[b->n++] = x;
}
static void putn(struct bytes *b, const void *p, size_t n) {
  grow(b, n);
  memcpy(b->p + b->n, p, n);
  b->n += n;
}
static void put16(struct bytes *b, uint16_t x) {
  put(b, x);
  put(b, x >> 8);
}

static struct bytes read_file(const char *name) {
  FILE *f = fopen(name, "rb");
  struct bytes b = {0};
  uint8_t buf[8192];

  if (!f)
    die(strerror(errno));

  for (;;) {
    size_t n = fread(buf, 1, sizeof buf, f);
    putn(&b, buf, n);
    if (n < sizeof buf)
      break;
  }
  if (ferror(f))
    die("read failed");
  fclose(f);
  return b;
}

static void write_file(const char *name, const struct bytes *b) {
  FILE *f = fopen(name, "wb");

  if (!f)
    die(strerror(errno));
  if (fwrite(b->p, 1, b->n, f) != b->n || fclose(f))
    die("write failed");
}

/* Bounds-checked reader over a slice of the input file. */
struct reader {
  const uint8_t *p;
  size_t pos, end;
};

static uint8_t get8(struct reader *r) {
  if (r->pos >= r->end)
    die("packed data is truncated or corrupt");
  return r->p[r->pos++];
}
static uint16_t get16(struct reader *r) {
  uint16_t x = get8(r);
  return x | ((uint16_t)get8(r) << 8);
}

/* Mirrors GETBIT in exepack.asm: the next word is loaded right after the
   16th bit of the current one is consumed. */
struct bits {
  struct reader *r;
  uint16_t word;
  unsigned left;
};

static unsigned getbit(struct bits *b) {
  unsigned bit = b->word & 1;

  b->word >>= 1;
  if (!--b->left) {
    b->word = get16(b->r);
    b->left = 16;
  }
  return bit;
}

static struct bytes lz_decompress(struct reader *r) {
  struct bytes out = {0};
  struct bits b = {r, 0, 16};

  b.word = get16(r);
  for (;;) {
    if (getbit(&b)) {
      put(&out, get8(r));
      continue;
    }

    unsigned len;
    int offset;
    if (!getbit(&b)) {
      len = getbit(&b) << 1;
      len = (len | getbit(&b)) + 2;
      offset = (int)get8(r) - 256;
    } else {
      uint8_t lo = get8(r), hi = get8(r);
      offset = (int)(((0xe0 | (hi >> 3)) << 8) | lo) - 0x10000;
      len = hi & 7;
      if (len)
        len += 2;
      else {
        uint8_t x = get8(r);
        if (x == 0)
          break;
        if (x == 1)
          continue; /* segment change: only DS/ES normalization */
        len = x + 1u;
      }
    }

    if ((size_t)-offset > out.n)
      die("packed data references before start of image");
    for (unsigned i = 0; i < len; ++i)
      put(&out, out.p[out.n + offset]);
  }
  return out;
}

/* Returns linear relocation addresses, mirroring RELOC04..RELOC20. */
static uint32_t *read_relocations(struct reader *r, uint16_t *count) {
  uint32_t *relocations = NULL, linear = 0;
  size_t n = 0, cap = 0;

  for (;;) {
    uint16_t delta = get8(r);

    if (!delta) {
      delta = get16(r);
      if (delta == 0) {
        linear += 0xfff0;
        continue;
      }
      if (delta == 1)
        break;
    }
    linear += delta;
    if (n == cap) {
      cap = cap ? cap * 2 : 256;
      uint32_t *p = realloc(relocations, cap * sizeof *relocations);
      if (!p)
        die("out of memory");
      relocations = p;
    }
    if (n == 0xffff)
      die("too many relocations");
    relocations[n++] = linear;
  }
  *count = (uint16_t)n;
  return relocations;
}

/* The stub loads the relocation table with MOV SI,imm right after '*FAB*'. */
static size_t find_relocation_table(const uint8_t *segment, size_t n) {
  static const uint8_t pattern[] = {'*', 'F', 'A', 'B', '*', 0x0e, 0x1f, 0xbe};

  for (size_t i = 0; i + sizeof pattern + 2 <= n; ++i)
    if (!memcmp(segment + i, pattern, sizeof pattern))
      return rd16(segment + i + sizeof pattern);
  die("unknown LZEXE decompressor: relocation table not found");
  return 0;
}

static uint16_t sub_clamp(uint16_t a, uint16_t b) { return a > b ? a - b : 0; }

int main(int argc, char **argv) {
  if (argc != 3)
    die("usage: unlzexe INPUT.EXE OUTPUT.EXE");

  printf("UNLZEXE Linux C port\n\n");
  printf("Unpacking %s\n", argv[1]);
  struct bytes input_file = read_file(argv[1]);
  const uint8_t *h = input_file.p;

  printf("Reading MZ header...\n");
  if (input_file.n < 32 || rd16(h) != 0x5a4d)
    die("not an MZ executable");
  if (!memcmp(h + 28, "LZ09", 4))
    die("LZEXE 0.90 files are not supported");
  if (memcmp(h + 28, "LZ91", 4))
    die("this file was not packed with LZEXE 0.91");

  size_t image_offset = (size_t)rd16(h + 8) * 16;
  size_t declared = (size_t)(rd16(h + 4) ? rd16(h + 4) - 1 : 0) * 512 +
                    (rd16(h + 2) ? rd16(h + 2) : 512);
  size_t private_offset = image_offset + (size_t)rd16(h + 22) * 16;
  if (declared > input_file.n || private_offset + PRIVATE > declared)
    die("unsupported or malformed LZEXE executable");

  const uint8_t *priv = input_file.p + private_offset;
  uint16_t initial_ip = rd16(priv + 0), initial_cs = rd16(priv + 2);
  uint16_t initial_sp = rd16(priv + 4), initial_ss = rd16(priv + 6);
  uint16_t packed_paragraphs = rd16(priv + 8), shift = rd16(priv + 10);
  uint16_t private_size = rd16(priv + 12);
  if (packed_paragraphs != rd16(h + 22) ||
      private_offset + private_size > declared)
    die("malformed LZEXE private header");

  printf("Decompressing executable image...\n");
  struct reader packed = {input_file.p, image_offset, private_offset};
  struct bytes image = lz_decompress(&packed);

  printf("Reading relocation table...\n");
  size_t reloc_offset =
      find_relocation_table(priv, private_size);
  if (reloc_offset >= private_size)
    die("malformed LZEXE relocation table");
  struct reader relocs = {input_file.p, private_offset + reloc_offset,
                          private_offset + private_size};
  uint16_t relocation_count;
  uint32_t *relocations = read_relocations(&relocs, &relocation_count);
  for (uint16_t i = 0; i < relocation_count; ++i)
    if (relocations[i] + 2 > image.n)
      die("relocation outside of executable image");

  printf("Writing MZ executable...\n");
  struct bytes output_file = {0};
  uint8_t empty_header[HEADER] = {0};
  putn(&output_file, empty_header, sizeof empty_header);
  for (uint16_t i = 0; i < relocation_count; ++i) {
    put16(&output_file, relocations[i] & 0xffff);
    put16(&output_file, (uint16_t)(relocations[i] >> 16 << 12));
  }
  while (output_file.n & 15)
    put(&output_file, 0);
  uint16_t header_paragraphs = (uint16_t)(output_file.n / 16);
  putn(&output_file, image.p, image.n);

  /* Inverse of write_output_header() in lzexe.c. */
  uint16_t extra_paragraphs = shift + (private_size + 15) / 16 + 9;
  uint16_t maximum = rd16(h + 12);
  uint8_t *o = output_file.p;

  wr16(o + 0, 0x5a4d);
  wr16(o + 2, output_file.n % 512);
  wr16(o + 4, (output_file.n + 511) / 512);
  wr16(o + 6, relocation_count);
  wr16(o + 8, header_paragraphs);
  wr16(o + 10, sub_clamp(rd16(h + 10), extra_paragraphs));
  wr16(o + 12, maximum == 0xffff ? 0xffff : sub_clamp(maximum,
                                                       extra_paragraphs));
  wr16(o + 14, initial_ss);
  wr16(o + 16, initial_sp);
  wr16(o + 18, 0);
  wr16(o + 20, initial_ip);
  wr16(o + 22, initial_cs);
  wr16(o + 24, HEADER);
  wr16(o + 26, 0);

  if (declared < input_file.n) {
    printf("Copying %zu bytes of overlay data...\n", input_file.n - declared);
    putn(&output_file, input_file.p + declared, input_file.n - declared);
  }
  write_file(argv[2], &output_file);

  printf("\nDone: %zu -> %zu bytes, %u relocations\n", input_file.n,
         output_file.n, relocation_count);

  free(relocations);
  free(image.p);
  free(input_file.p);
  free(output_file.p);
  return 0;
}
