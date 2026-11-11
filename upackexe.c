/* Linux-hosted port of UPACKEXE 1.00: unpacks Microsoft EXEPACK files. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HEADER = 0x1c, RELOC_SEARCH = 0x40, RELOC_ID = 'p' | ('t' << 8) };

struct bytes {
  uint8_t *p;
  size_t n, cap;
};

static void die(const char *s) {
  fprintf(stderr, "upackexe: %s\n", s);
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

/* Bounds-checked access to the input file. */
static const struct bytes *input;

static uint8_t in8(long pos) {
  if (pos < 0 || (size_t)pos >= input->n)
    die("packed EXE is truncated or corrupt");
  return input->p[pos];
}
static uint16_t in16(long pos) {
  return (uint16_t)in8(pos) | ((uint16_t)in8(pos + 1) << 8);
}

/* Steps back over one block marker; returns the marker byte. */
static uint8_t previous_block(long *pos) {
  uint8_t marker = in8(*pos);

  switch (marker & 0xfe) {
  case 0xb0:
    *pos -= 4;
    break;
  case 0xb2:
    *pos -= (long)in16(*pos - 2) + 3;
    break;
  default:
    die("modified EXE file: unable to unpack");
  }
  return marker;
}

static long unpack_relocations(struct bytes *output, long packed_header,
                               uint16_t *count) {
  long pos = packed_header + 0x10f;
  int tries = 0;

  do {
    ++pos;
    ++tries;
  } while (tries <= RELOC_SEARCH && in16(pos) != RELOC_ID);
  if (tries > RELOC_SEARCH)
    die("start of relocation table not found");

  pos += 2;
  *count = 0;
  for (unsigned segment = 0; segment < 16; ++segment) {
    uint16_t n = in16(pos);

    pos += 2;
    for (uint16_t i = 0; i < n; ++i, pos += 2) {
      put16(output, in16(pos));
      put16(output, (uint16_t)(segment << 12));
      ++*count;
    }
  }
  return pos;
}

static void unpack_image(struct bytes *output, long packed_header,
                         long image_offset) {
  long *markers = NULL;
  size_t count = 0, cap = 0;
  long pos = packed_header - 1;
  uint8_t marker = 0;

  while (in8(pos) == 0xff)
    --pos;

  while (!(marker & 1)) {
    if (count == cap) {
      cap = cap ? cap * 2 : 256;
      long *p = realloc(markers, cap * sizeof *markers);
      if (!p)
        die("out of memory");
      markers = p;
    }
    markers[count++] = pos;
    marker = previous_block(&pos);
  }

  if (pos + 1 < image_offset)
    die("packed EXE is corrupt");
  if (pos + 1 > image_offset)
    putn(output, input->p + image_offset, (size_t)(pos + 1 - image_offset));

  while (count--) {
    pos = markers[count];
    marker = in8(pos);
    uint16_t n = in16(pos - 2);
    pos -= 3;

    if ((marker & 0xfe) == 0xb0) {
      uint8_t fill = in8(pos);
      for (uint16_t i = 0; i < n; ++i)
        put(output, fill);
    } else {
      long start = pos - n + 1;
      if (n) {
        in8(start);
        in8(pos);
        putn(output, input->p + start, n);
      }
    }
  }
  free(markers);
}

int main(int argc, char **argv) {
  if (argc != 3)
    die("usage: upackexe INPUT.EXE OUTPUT.EXE\n"
        "unpacks files packed with Microsoft EXEPACK");

  printf("UPACKEXE Linux C port - Microsoft EXEPACK unpacker\n\n");
  printf("Unpacking %s\n", argv[1]);
  struct bytes input_file = read_file(argv[1]);
  input = &input_file;

  printf("Reading header...\n");
  if (input_file.n < HEADER || rd16(input_file.p) != 0x5a4d)
    die("not an EXE file");

  const uint8_t *h = input_file.p;
  uint16_t initial_ip = rd16(h + 20);
  long packed_header = ((long)rd16(h + 22) << 4) + ((long)rd16(h + 8) << 4);
  long image_offset = (long)rd16(h + 8) << 4;

  if (rd16(h + 6) != 0 || rd16(h + 16) != 0x80 ||
      in16(packed_header + initial_ip) != 0xc08c)
    die("this file was not packed with EXEPACK");

  struct bytes output_file = {0};
  uint8_t empty_header[HEADER] = {0};
  uint16_t stack = initial_ip == 0x14 ? 0x0a : 0x08;
  uint16_t relocations;

  putn(&output_file, empty_header, sizeof empty_header);

  printf("Unpacking relocation table...\n");
  unpack_relocations(&output_file, packed_header, &relocations);
  while (output_file.n & 15)
    put(&output_file, 0);
  uint16_t header_paragraphs = (uint16_t)(output_file.n >> 4);

  printf("Unpacking EXE image...\n");
  unpack_image(&output_file, packed_header, image_offset);

  size_t declared = (size_t)(rd16(h + 4) - 1) * 512 +
                    (rd16(h + 2) ? rd16(h + 2) : 512);
  if (declared != input_file.n) {
    printf("*** Warning: internal overlays detected:\n");
    printf("The EXE file is %zu bytes but should be %zu bytes.\n",
           input_file.n, declared);
    printf("Overlays are not copied, the EXE file may not work.\n");
  }

  printf("Updating header...\n");
  uint8_t *o = output_file.p;
  wr16(o + 0, 0x5a4d);
  wr16(o + 2, output_file.n % 512);
  wr16(o + 4, (output_file.n + 511) / 512);
  wr16(o + 6, relocations);
  wr16(o + 8, header_paragraphs);
  wr16(o + 10, rd16(h + 10));
  wr16(o + 12, rd16(h + 12));
  wr16(o + 14, in16(packed_header + stack + 2));
  wr16(o + 16, in16(packed_header + stack));
  wr16(o + 18, 0);
  wr16(o + 20, in16(packed_header));
  wr16(o + 22, in16(packed_header + 2));
  wr16(o + 24, HEADER);
  wr16(o + 26, 0);
  write_file(argv[2], &output_file);

  printf("\nDone: %zu -> %zu bytes\n", input_file.n, output_file.n);

  free(input_file.p);
  free(output_file.p);
  return 0;
}
