#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>

#define file 1
#define dir 2
#define err -1
#define META_MAX 256

typedef struct {
	char title[META_MAX];
	char artist[META_MAX];
} AudioMeta;

static uint32_t read_be24(const unsigned char *b) {
	return ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | (uint32_t)b[2];
}

static uint32_t read_be32(const unsigned char *b) {
	return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
	       ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static uint32_t read_le32(const unsigned char *b) {
	return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
	       ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static int read_syncsafe(const unsigned char *b, uint32_t *out) {
	if ((b[0] | b[1] | b[2] | b[3]) & 0x80) return -1;
	*out = ((uint32_t)b[0] << 21) | ((uint32_t)b[1] << 14) |
	       ((uint32_t)b[2] << 7) | (uint32_t)b[3];
	return 0;
}

static const char *get_basename(const char *path) {
	const char *slash = strrchr(path, '/');
	return slash ? slash + 1 : path;
}

static void trim_trailing(char *s) {
	size_t len = strlen(s);
	while (len > 0) {
		unsigned char ch = (unsigned char)s[len - 1];
		if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
			s[--len] = '\0';
		} else {
			break;
		}
	}
}

static void utf8_append(char *dst, size_t dst_size, size_t *pos, uint32_t cp) {
	if (cp < 0x80) {
		if (*pos + 1 < dst_size) {
			dst[(*pos)++] = (char)cp;
		}
	} else if (cp < 0x800) {
		if (*pos + 2 < dst_size) {
			dst[(*pos)++] = (char)(0xC0 | (cp >> 6));
			dst[(*pos)++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp < 0x10000) {
		if (*pos + 3 < dst_size) {
			dst[(*pos)++] = (char)(0xE0 | (cp >> 12));
			dst[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			dst[(*pos)++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp <= 0x10FFFF) {
		if (*pos + 4 < dst_size) {
			dst[(*pos)++] = (char)(0xF0 | (cp >> 18));
			dst[(*pos)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
			dst[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			dst[(*pos)++] = (char)(0x80 | (cp & 0x3F));
		}
	}
}

static void decode_text(const unsigned char *data, size_t len, unsigned char enc,
                        char *out, size_t out_size) {
	size_t pos = 0;
	if (out_size == 0) return;
	out[0] = '\0';

	if (enc == 0) {
		/* ISO-8859-1 */
		for (size_t i = 0; i < len && data[i] != 0; i++) {
			utf8_append(out, out_size, &pos, data[i]);
		}
	} else if (enc == 3) {
		/* UTF-8 */
		for (size_t i = 0; i < len && data[i] != 0 && pos + 1 < out_size; i++) {
			out[pos++] = (char)data[i];
		}
	} else if (enc == 1 || enc == 2) {
		/* UTF-16 with BOM (1) or UTF-16BE (2) */
		int le = 0;
		size_t i = 0;
		if (enc == 1) {
			if (len < 2) return;
			if (data[0] == 0xFF && data[1] == 0xFE) {
				le = 1;
			} else if (data[0] == 0xFE && data[1] == 0xFF) {
				le = 0;
			} else {
				return;
			}
			i = 2;
		}
		while (i + 1 < len) {
			uint32_t u1 = le ? ((uint32_t)data[i] | ((uint32_t)data[i + 1] << 8))
			                 : (((uint32_t)data[i] << 8) | (uint32_t)data[i + 1]);
			i += 2;
			if (u1 == 0) break;
			if (u1 >= 0xD800 && u1 <= 0xDBFF && i + 1 < len) {
				uint32_t u2 = le ? ((uint32_t)data[i] | ((uint32_t)data[i + 1] << 8))
				                 : (((uint32_t)data[i] << 8) | (uint32_t)data[i + 1]);
				if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
					i += 2;
					u1 = 0x10000 + (((u1 - 0xD800) << 10) | (u2 - 0xDC00));
				}
			}
			utf8_append(out, out_size, &pos, u1);
		}
	} else {
		return;
	}

	out[pos] = '\0';
	trim_trailing(out);
}

static void read_id3v2_at(FILE *fp, long start_offset, AudioMeta *meta) {
	unsigned char hdr[10];
	uint32_t tag_size;

	if (fseek(fp, 0, SEEK_END) != 0) return;
	long file_size = ftell(fp);
	if (file_size < 0 || start_offset < 0 || start_offset + 10 > file_size) return;

	if (fseek(fp, start_offset, SEEK_SET) != 0) return;
	if (fread(hdr, 1, 10, fp) != 10) return;
	if (memcmp(hdr, "ID3", 3) != 0) return;

	unsigned char major = hdr[3];
	unsigned char flags = hdr[5];
	if (major < 2 || major > 4) return;
	if (read_syncsafe(hdr + 6, &tag_size) != 0) return;

	long tag_end = start_offset + 10 + (long)tag_size;
	if (tag_end > file_size) tag_end = file_size;
	long pos = start_offset + 10;

	if ((major == 3 || major == 4) && (flags & 0x40)) {
		unsigned char eb[4];
		uint32_t ext_size;
		if (pos + 4 > tag_end || fread(eb, 1, 4, fp) != 4) return;
		if (major == 4) {
			if (read_syncsafe(eb, &ext_size) != 0 || ext_size < 4) return;
			if (pos + (long)ext_size > tag_end) return;
			pos += (long)ext_size;
		} else {
			ext_size = read_be32(eb);
			if (pos + 4 + (long)ext_size > tag_end) return;
			pos += 4 + (long)ext_size;
		}
		if (fseek(fp, pos, SEEK_SET) != 0) return;
	}

	while (pos < tag_end && (meta->title[0] == '\0' || meta->artist[0] == '\0')) {
		unsigned char fh[10];
		uint32_t frame_size;
		size_t header_len = (major == 2) ? 6 : 10;

		if (pos + (long)header_len > tag_end) break;
		if (fread(fh, 1, header_len, fp) != header_len) break;
		if (fh[0] == 0) break;

		if (major == 2) {
			frame_size = read_be24(fh + 3);
		} else if (major == 4) {
			if (read_syncsafe(fh + 4, &frame_size) != 0) break;
		} else {
			frame_size = read_be32(fh + 4);
		}

		if (frame_size == 0 || (long)frame_size > tag_end - pos - (long)header_len) break;

		char *target = NULL;
		if (major == 2) {
			if (memcmp(fh, "TT2", 3) == 0 && meta->title[0] == '\0') {
				target = meta->title;
			} else if (memcmp(fh, "TP1", 3) == 0 && meta->artist[0] == '\0') {
				target = meta->artist;
			}
		} else {
			if (memcmp(fh, "TIT2", 4) == 0 && meta->title[0] == '\0') {
				target = meta->title;
			} else if (memcmp(fh, "TPE1", 4) == 0 && meta->artist[0] == '\0') {
				target = meta->artist;
			}
		}

		long next_pos = pos + (long)header_len + (long)frame_size;
		if (target) {
			uint32_t skip = 0;
			int unsupported = 0;
			if (major == 3) {
				if (fh[9] & 0xC0) unsupported = 1;
				if (fh[9] & 0x20) skip += 1;
			} else if (major == 4) {
				if (fh[9] & 0x0C) unsupported = 1;
				if (fh[9] & 0x40) skip += 1;
				if (fh[9] & 0x01) skip += 4;
			}

			if (!unsupported && frame_size > skip) {
				if (skip > 0 && fseek(fp, (long)skip, SEEK_CUR) != 0) break;
				uint32_t avail = frame_size - skip;
				unsigned char buf[1024];
				size_t to_read = avail < sizeof(buf) ? avail : sizeof(buf);
				if (fread(buf, 1, to_read, fp) == to_read && to_read >= 1) {
					decode_text(buf + 1, to_read - 1, buf[0], target, META_MAX);
				}
			}
		}

		if (fseek(fp, next_pos, SEEK_SET) != 0) break;
		pos = next_pos;
	}
}

static void read_id3v1(FILE *fp, AudioMeta *meta) {
	unsigned char buf[128];
	if (fseek(fp, 0, SEEK_END) != 0) return;
	if (ftell(fp) < 128) return;
	if (fseek(fp, -128, SEEK_END) != 0) return;
	if (fread(buf, 1, 128, fp) != 128) return;
	if (memcmp(buf, "TAG", 3) != 0) return;

	if (meta->title[0] == '\0') {
		decode_text(buf + 3, 30, 0, meta->title, META_MAX);
	}
	if (meta->artist[0] == '\0') {
		decode_text(buf + 33, 30, 0, meta->artist, META_MAX);
	}
}

static void read_flac_meta(FILE *fp, AudioMeta *meta) {
	if (fseek(fp, 4, SEEK_SET) != 0) return;

	for (;;) {
		unsigned char bh[4];
		if (fread(bh, 1, 4, fp) != 4) break;
		int is_last = (bh[0] & 0x80) != 0;
		unsigned char type = bh[0] & 0x7F;
		uint32_t len = read_be24(bh + 1);

		if (type == 4) {
			/* VORBIS_COMMENT */
			uint32_t remaining = len;
			unsigned char lbuf[4];
			if (remaining < 4 || fread(lbuf, 1, 4, fp) != 4) break;
			remaining -= 4;
			uint32_t vendor_len = read_le32(lbuf);
			if (vendor_len > remaining) break;
			if (fseek(fp, (long)vendor_len, SEEK_CUR) != 0) break;
			remaining -= vendor_len;

			if (remaining < 4 || fread(lbuf, 1, 4, fp) != 4) break;
			remaining -= 4;
			uint32_t count = read_le32(lbuf);

			for (uint32_t i = 0; i < count && remaining >= 4; i++) {
				if (fread(lbuf, 1, 4, fp) != 4) break;
				remaining -= 4;
				uint32_t clen = read_le32(lbuf);
				if (clen > remaining) break;

				char buf[1024];
				size_t to_read = clen < sizeof(buf) - 1 ? clen : sizeof(buf) - 1;
				if (fread(buf, 1, to_read, fp) != to_read) break;
				buf[to_read] = '\0';
				if (clen > to_read && fseek(fp, (long)(clen - to_read), SEEK_CUR) != 0) break;
				remaining -= clen;

				if (strncasecmp(buf, "TITLE=", 6) == 0 && meta->title[0] == '\0') {
					decode_text((const unsigned char *)buf + 6, to_read - 6, 3,
					            meta->title, META_MAX);
				} else if (strncasecmp(buf, "ARTIST=", 7) == 0 && meta->artist[0] == '\0') {
					decode_text((const unsigned char *)buf + 7, to_read - 7, 3,
					            meta->artist, META_MAX);
				}

				if (meta->title[0] != '\0' && meta->artist[0] != '\0') break;
			}
			break;
		} else {
			if (fseek(fp, (long)len, SEEK_CUR) != 0) break;
		}

		if (is_last) break;
	}
}

static void read_wav_meta(FILE *fp, AudioMeta *meta) {
	unsigned char hdr[12];
	if (fseek(fp, 0, SEEK_END) != 0) return;
	long file_size = ftell(fp);
	if (file_size < 12) return;

	if (fseek(fp, 0, SEEK_SET) != 0) return;
	if (fread(hdr, 1, 12, fp) != 12) return;
	if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) return;

	long pos = 12;
	while (pos + 8 <= file_size && (meta->title[0] == '\0' || meta->artist[0] == '\0')) {
		unsigned char ch[8];
		if (fseek(fp, pos, SEEK_SET) != 0) break;
		if (fread(ch, 1, 8, fp) != 8) break;
		uint32_t size = read_le32(ch + 4);
		if (size > (uint32_t)(file_size - pos - 8)) break;

		if (memcmp(ch, "LIST", 4) == 0 && size >= 4) {
			unsigned char form[4];
			if (fread(form, 1, 4, fp) == 4 && memcmp(form, "INFO", 4) == 0) {
				long sub_pos = pos + 12;
				long sub_end = pos + 8 + (long)size;
				while (sub_pos + 8 <= sub_end) {
					unsigned char sh[8];
					if (fseek(fp, sub_pos, SEEK_SET) != 0) break;
					if (fread(sh, 1, 8, fp) != 8) break;
					uint32_t sub_size = read_le32(sh + 4);
					if (sub_size > (uint32_t)(sub_end - sub_pos - 8)) break;

					char *target = NULL;
					if (memcmp(sh, "INAM", 4) == 0 && meta->title[0] == '\0') {
						target = meta->title;
					} else if (memcmp(sh, "IART", 4) == 0 && meta->artist[0] == '\0') {
						target = meta->artist;
					}

					if (target) {
						unsigned char buf[1024];
						size_t to_read = sub_size < sizeof(buf) ? sub_size : sizeof(buf);
						if (fread(buf, 1, to_read, fp) == to_read) {
							decode_text(buf, to_read, 3, target, META_MAX);
						}
					}

					long step = 8 + (long)sub_size + (long)(sub_size & 1);
					if (step <= 0 || sub_pos > sub_end - step) break;
					sub_pos += step;
				}
			}
		} else if ((memcmp(ch, "id3 ", 4) == 0 || memcmp(ch, "ID3 ", 4) == 0) && size >= 10) {
			read_id3v2_at(fp, pos + 8, meta);
		}

		long step = 8 + (long)size + (long)(size & 1);
		if (step <= 0 || pos > file_size - step) break;
		pos += step;
	}
}

static void read_audio_meta(const char *path, AudioMeta *meta) {
	memset(meta, 0, sizeof(*meta));
	FILE *fp = fopen(path, "rb");
	if (!fp) return;

	unsigned char magic[4];
	if (fread(magic, 1, 4, fp) == 4) {
		if (memcmp(magic, "fLaC", 4) == 0) {
			read_flac_meta(fp, meta);
		} else if (memcmp(magic, "RIFF", 4) == 0) {
			read_wav_meta(fp, meta);
		} else {
			if (memcmp(magic, "ID3", 3) == 0) {
				read_id3v2_at(fp, 0, meta);
			}
			if (meta->title[0] == '\0' || meta->artist[0] == '\0') {
				read_id3v1(fp, meta);
			}
		}
	}

	fclose(fp);
}

void print_track_info(const char *path) {
	AudioMeta meta;
	read_audio_meta(path, &meta);

	if (meta.title[0] != '\0' && meta.artist[0] != '\0') {
		printf("%s - %s\n", meta.title, meta.artist);
	} else if (meta.title[0] != '\0') {
		puts(meta.title);
	} else if (meta.artist[0] != '\0') {
		puts(meta.artist);
	} else {
		puts(get_basename(path));
	}
}

int check_file(const char *path) {
	struct stat st;
	if (stat(path, &st) != 0) {
		perror("stat");
		return -1;
	}

	if (S_ISDIR(st.st_mode)) return 2;
	if (S_ISREG(st.st_mode)) return 1;
	return -1;
}

char **load_folder_files(const char *dir_path, size_t *out_count) {
	*out_count = 0;
	DIR *d = opendir(dir_path);
	if (!d) {
		perror("opendir");
		return NULL;
	}

	char **files = NULL;
	size_t cap = 0;
	struct dirent *ent;

	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

		size_t need = strlen(dir_path) + 1 + strlen(ent->d_name) + 1;
		char *full = malloc(need);
		if (!full) break;
		snprintf(full, need, "%s/%s", dir_path, ent->d_name);

		struct stat st;
		if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
			if (*out_count == cap) {
				size_t next_cap = cap ? cap * 2 : 16;
				char **tmp = realloc(files, next_cap * sizeof(*files));
				if (!tmp) {
					free(full);
					break;
				}
				files = tmp;
				cap = next_cap;
			}
			files[(*out_count)++] = full;
		} else {
			free(full);
		}
	}

	closedir(d);
	return files;
}

void free_file_list(char **files, size_t count) {
    for (size_t i = 0; i < count; i++) free(files[i]);
    free(files);
}

int load_and_play(ma_engine *engine, const char *path, ma_sound *sound, int *sound_loaded) {
	if (*sound_loaded) {
		ma_sound_uninit(sound);
		*sound_loaded = 0;
	}

	if (access(path, F_OK) != 0) {
		puts("File doesn't exist.");
		return -1;
	}

	ma_result res = ma_sound_init_from_file(engine, path, MA_SOUND_FLAG_STREAM, NULL, NULL, sound);
	if (res != MA_SUCCESS) {
		fprintf(stderr, "Failed to load: %s\n", path);
		return -1;
	}

	*sound_loaded = 1;
	ma_sound_start(sound);
	return 0;
}

int main(int argc, char *argv[]) {
	ma_result result;
	ma_engine engine;
	ma_sound sound;
	int sound_loaded = 0;
	char **files = NULL;
	size_t file_count = 0;
	size_t current = 0;
	int c;
	int res;

	if (argc < 2) {
		fprintf(stderr, "Usage: %s <file|folder>\n", argv[0]);
		return 1;
	}

	res = check_file(argv[1]);
	if (res == err) {
		perror("The file is fucked btw");
		return 1;
	}

	if (res == dir) {
		files = load_folder_files(argv[1], &file_count);
		if (!files || file_count == 0) {
			free_file_list(files, file_count);
			fprintf(stderr, "No files found in folder.\n");
			return 1;
		}
	} else {
		files = &argv[1];
		file_count = 1;
	}

	result = ma_engine_init(NULL, &engine);
	if (result != MA_SUCCESS) {
		if (res == dir) free_file_list(files, file_count);
		return 1;
	}

	load_and_play(&engine, files[current], &sound, &sound_loaded);

	system("stty -icanon -echo");

	/* Me shit */
	printf("\033[1;34mSTAP - Shitty Terminal Audio Player\033[0m\n");
	puts("'h' - help");

	while ((c = getchar()) != EOF) {
		if (c == 'q' || c == 'Q') {
			break;
		} else if (c == 'h' || c == 'H') {
			puts("p - pause, n - skip, v - info, q - quit, h - help");
		} else if (c == 'v' || c == 'V') {
			print_track_info(files[current]);
		} else if ((c == 'p' || c == 'P') && sound_loaded) {
			if (ma_sound_is_playing(&sound)) {
				ma_sound_stop(&sound);
				puts("Paused");
			} else {
				ma_sound_start(&sound);
				puts("Playing");
			}
		} else if ((c == 'n' || c == 'N') && file_count > 1) {
			current = (current + 1) % file_count;
			load_and_play(&engine, files[current], &sound, &sound_loaded);
			print_track_info(files[current]);
		}
	}

	/* uninit bryufsfwaufe */
	system("stty sane");
	if (sound_loaded) ma_sound_uninit(&sound);
	ma_engine_uninit(&engine);
	if (res == dir) free_file_list(files, file_count);

	return 0;
}
