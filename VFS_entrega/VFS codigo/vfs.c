/*
 * Sistema de Archivos Virtual (VFS) basado en nodos-i.
 * Implementacion de referencia para Sistemas Operativos.
 *
 * Bloque: 1024 bytes
 * Apuntadores: uint32_t
 * 128 nodos-i de 64 bytes
 * 128 entradas de directorio de 32 bytes
 *
 * Compilar: make
 */

#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <errno.h>
#include <sys/stat.h>

#define BLOCK_SIZE       1024u
#define POINTERS         256u
#define DIRECT_COUNT     10u
#define INODE_COUNT      128u
#define DIR_COUNT        128u
#define NAME_SIZE        28u
#define MAX_FILE_BLOCKS  (DIRECT_COUNT + POINTERS + POINTERS * POINTERS)
#define MAGIC            "VFS_INODE_ESCOM"

#pragma pack(push, 1)
typedef struct {
    uint8_t used;
    uint32_t size_bytes;
    uint32_t data_blocks;
    int64_t created;
    uint32_t direct[DIRECT_COUNT];
    uint32_t indirect_simple;
    uint32_t indirect_double;
} Inode;
#pragma pack(pop)

typedef struct {
    char name[NAME_SIZE];   /* 27 caracteres + '\0' */
    uint32_t inode_number;
} DirEntry;

typedef struct {
    char magic[16];
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t total_inodes;
    uint32_t free_inodes;
    uint32_t free_data_blocks;
    uint32_t inode_bitmap_start;
    uint32_t data_bitmap_start;
    uint32_t data_bitmap_blocks;
    uint32_t inode_table_start;
    uint32_t root_start;
    uint32_t root_blocks;
    uint32_t data_start;
    uint8_t reserved[BLOCK_SIZE - 16 - 12 * sizeof(uint32_t)];
} Superblock;

_Static_assert(sizeof(Inode) == 65, "Inode empaquetado debe medir 65 bytes");
_Static_assert(sizeof(DirEntry) == 32, "DirEntry debe medir 32 bytes");
_Static_assert(sizeof(Superblock) == BLOCK_SIZE, "Superblock debe medir 1024 bytes");

static int seek_block(FILE *fp, uint32_t block) {
    return fseek(fp, (long)((uint64_t)block * BLOCK_SIZE), SEEK_SET);
}

static int read_block(FILE *fp, uint32_t block, void *buffer) {
    return seek_block(fp, block) == 0 &&
           fread(buffer, 1, BLOCK_SIZE, fp) == BLOCK_SIZE;
}

static int write_block(FILE *fp, uint32_t block, const void *buffer) {
    return seek_block(fp, block) == 0 &&
           fwrite(buffer, 1, BLOCK_SIZE, fp) == BLOCK_SIZE;
}

static int read_super(FILE *fp, Superblock *sb) {
    if (seek_block(fp, 0) != 0 ||
        fread(sb, 1, sizeof(*sb), fp) != sizeof(*sb)) return 0;
    return memcmp(sb->magic, MAGIC, strlen(MAGIC)) == 0 &&
           sb->block_size == BLOCK_SIZE &&
           sb->data_start < sb->total_blocks;
}

static int write_super(FILE *fp, const Superblock *sb) {
    return seek_block(fp, 0) == 0 &&
           fwrite(sb, 1, sizeof(*sb), fp) == sizeof(*sb);
}

static int read_inode(FILE *fp, const Superblock *sb, uint32_t n, Inode *ino) {
    if (n >= sb->total_inodes) return 0;
    long offset = (long)((uint64_t)sb->inode_table_start * BLOCK_SIZE +
                         (uint64_t)n * sizeof(Inode));
    return fseek(fp, offset, SEEK_SET) == 0 &&
           fread(ino, 1, sizeof(*ino), fp) == sizeof(*ino);
}

static int write_inode(FILE *fp, const Superblock *sb, uint32_t n,
                       const Inode *ino) {
    if (n >= sb->total_inodes) return 0;
    long offset = (long)((uint64_t)sb->inode_table_start * BLOCK_SIZE +
                         (uint64_t)n * sizeof(Inode));
    return fseek(fp, offset, SEEK_SET) == 0 &&
           fwrite(ino, 1, sizeof(*ino), fp) == sizeof(*ino);
}

static int bit_get(const unsigned char *map, uint32_t bit) {
    return (map[bit / 8] >> (bit % 8)) & 1;
}

static void bit_set(unsigned char *map, uint32_t bit, int value) {
    unsigned char mask = (unsigned char)(1u << (bit % 8));
    if (value) map[bit / 8] |= mask;
    else map[bit / 8] &= (unsigned char)~mask;
}

static int bitmap_change(FILE *fp, uint32_t start, uint32_t bit, int value) {
    unsigned char byte;
    uint32_t block = start + (bit / (BLOCK_SIZE * 8u));
    uint32_t byte_in_block = (bit / 8u) % BLOCK_SIZE;
    if (seek_block(fp, block) != 0 ||
        fseek(fp, (long)((uint64_t)block * BLOCK_SIZE + byte_in_block),
              SEEK_SET) != 0 ||
        fread(&byte, 1, 1, fp) != 1) return 0;
    unsigned char mask = (unsigned char)(1u << (bit % 8u));
    if (value) byte |= mask;
    else byte &= (unsigned char)~mask;
    return fseek(fp, (long)((uint64_t)block * BLOCK_SIZE + byte_in_block),
                 SEEK_SET) == 0 && fwrite(&byte, 1, 1, fp) == 1;
}

static int inode_bit(FILE *fp, uint32_t n, int value) {
    return bitmap_change(fp, 1, n, value);
}

static int data_bit(FILE *fp, const Superblock *sb, uint32_t block, int value) {
    if (block < sb->data_start || block >= sb->total_blocks) return 0;
    return bitmap_change(fp, sb->data_bitmap_start,
                         block - sb->data_start, value);
}

static int find_free_inode(FILE *fp, const Superblock *sb, uint32_t *result) {
    unsigned char map[BLOCK_SIZE];
    if (!read_block(fp, sb->inode_bitmap_start, map)) return 0;
    for (uint32_t i = 0; i < sb->total_inodes; ++i) {
        if (!bit_get(map, i)) { *result = i; return 1; }
    }
    return 0;
}

static int find_free_data_block(FILE *fp, const Superblock *sb,
                                uint32_t *result) {
    unsigned char map[BLOCK_SIZE];
    uint32_t bits_per_block = BLOCK_SIZE * 8u;
    for (uint32_t b = 0; b < sb->data_bitmap_blocks; ++b) {
        if (!read_block(fp, sb->data_bitmap_start + b, map)) return 0;
        uint32_t limit = sb->total_blocks - sb->data_start - b * bits_per_block;
        if (limit > bits_per_block) limit = bits_per_block;
        for (uint32_t j = 0; j < limit; ++j) {
            if (!bit_get(map, j)) {
                *result = sb->data_start + b * bits_per_block + j;
                return 1;
            }
        }
    }
    return 0;
}

static int count_free_data(FILE *fp, const Superblock *sb, uint32_t *count) {
    unsigned char map[BLOCK_SIZE];
    uint32_t total = sb->total_blocks - sb->data_start;
    uint32_t free_count = 0, per = BLOCK_SIZE * 8u;
    for (uint32_t b = 0; b < sb->data_bitmap_blocks; ++b) {
        if (!read_block(fp, sb->data_bitmap_start + b, map)) return 0;
        uint32_t limit = total - b * per;
        if (limit > per) limit = per;
        for (uint32_t j = 0; j < limit; ++j)
            if (!bit_get(map, j)) ++free_count;
    }
    *count = free_count;
    return 1;
}

static int allocate_block(FILE *fp, const Superblock *sb, uint32_t *block) {
    unsigned char zero[BLOCK_SIZE] = {0};
    if (!find_free_data_block(fp, sb, block)) return 0;
    if (!data_bit(fp, sb, *block, 1) || !write_block(fp, *block, zero))
        return 0;
    return 1;
}

static int release_block(FILE *fp, const Superblock *sb, uint32_t block) {
    if (block == 0) return 1;
    unsigned char zero[BLOCK_SIZE] = {0};
    if (!write_block(fp, block, zero)) return 0;
    return data_bit(fp, sb, block, 0);
}

static int find_entry(FILE *fp, const Superblock *sb, const char *name,
                      DirEntry *found, uint32_t *position) {
    DirEntry entry;
    for (uint32_t i = 0; i < DIR_COUNT; ++i) {
        long off = (long)((uint64_t)sb->root_start * BLOCK_SIZE +
                          (uint64_t)i * sizeof(DirEntry));
        if (fseek(fp, off, SEEK_SET) != 0 ||
            fread(&entry, 1, sizeof(entry), fp) != sizeof(entry)) return -1;
        if (entry.name[0] && strcmp(entry.name, name) == 0) {
            if (found) *found = entry;
            if (position) *position = i;
            return 1;
        }
    }
    return 0;
}

static int find_free_entry(FILE *fp, const Superblock *sb, uint32_t *position) {
    DirEntry entry;
    for (uint32_t i = 0; i < DIR_COUNT; ++i) {
        long off = (long)((uint64_t)sb->root_start * BLOCK_SIZE +
                          (uint64_t)i * sizeof(DirEntry));
        if (fseek(fp, off, SEEK_SET) != 0 ||
            fread(&entry, 1, sizeof(entry), fp) != sizeof(entry)) return 0;
        if (!entry.name[0]) { *position = i; return 1; }
    }
    return 0;
}

static int write_entry(FILE *fp, const Superblock *sb, uint32_t pos,
                       const DirEntry *entry) {
    long off = (long)((uint64_t)sb->root_start * BLOCK_SIZE +
                      (uint64_t)pos * sizeof(DirEntry));
    return fseek(fp, off, SEEK_SET) == 0 &&
           fwrite(entry, 1, sizeof(*entry), fp) == sizeof(*entry);
}

static int format_disk(const char *path, uint32_t megabytes, int force) {
    if (megabytes == 0 || megabytes > UINT32_MAX / 1024u) {
        fprintf(stderr, "Error: tamano invalido.\n"); return 0;
    }
    struct stat st;
    if (stat(path, &st) == 0 && !force) {
        char answer[16];
        printf("El archivo '%s' ya existe. Sobrescribir? (s/N): ", path);
        if (!fgets(answer, sizeof(answer), stdin) ||
            (answer[0] != 's' && answer[0] != 'S')) {
            puts("Operacion cancelada."); return 0;
        }
    }

    uint32_t total = megabytes * 1024u;
    uint32_t bitmap_blocks = 1, data_blocks;
    for (;;) {
        if (total <= 14u + bitmap_blocks) {
            fprintf(stderr, "Error: disco demasiado pequeno.\n"); return 0;
        }
        data_blocks = total - (1u + 1u + bitmap_blocks + 8u + 4u);
        uint32_t needed = (data_blocks + BLOCK_SIZE * 8u - 1u) /
                          (BLOCK_SIZE * 8u);
        if (needed == bitmap_blocks) break;
        bitmap_blocks = needed;
    }

    Superblock sb;
    memset(&sb, 0, sizeof(sb));
    memcpy(sb.magic, MAGIC, strlen(MAGIC));
    sb.block_size = BLOCK_SIZE;
    sb.total_blocks = total;
    sb.total_inodes = INODE_COUNT;
    sb.free_inodes = INODE_COUNT;
    sb.inode_bitmap_start = 1;
    sb.data_bitmap_start = 2;
    sb.data_bitmap_blocks = bitmap_blocks;
    sb.inode_table_start = 2 + bitmap_blocks;
    sb.root_start = sb.inode_table_start + 9;
    sb.root_blocks = 4;
    sb.data_start = sb.root_start + sb.root_blocks;
    sb.free_data_blocks = total - sb.data_start;

    FILE *fp = fopen(path, "wb+");
    if (!fp) { perror("No se pudo crear el disco"); return 0; }
    if (fseek(fp, (long)((uint64_t)total * BLOCK_SIZE - 1), SEEK_SET) != 0 ||
        fputc(0, fp) == EOF) {
        perror("No se pudo dimensionar el disco"); fclose(fp); return 0;
    }

    unsigned char zero[BLOCK_SIZE] = {0};
    int ok = write_super(fp, &sb);
    for (uint32_t b = 1; ok && b < sb.data_start; ++b)
        ok = write_block(fp, b, zero);

    /* Los bits sobrantes del ultimo bitmap no representan bloques validos. */
    if (ok) {
        uint32_t valid = sb.total_blocks - sb.data_start;
        uint32_t capacity = sb.data_bitmap_blocks * BLOCK_SIZE * 8u;
        for (uint32_t bit = valid; bit < capacity; ++bit)
            if (!bitmap_change(fp, sb.data_bitmap_start, bit, 1)) {
                ok = 0; break;
            }
    }
    if (ok) ok = fflush(fp) == 0;
    fclose(fp);
    if (!ok) { fprintf(stderr, "Error durante el formateo.\n"); return 0; }
    printf("Disco '%s' formateado: %u MB, %u bloques de datos disponibles.\n",
           path, megabytes, sb.free_data_blocks);
    return 1;
}

static uint32_t index_blocks_for(uint32_t data_blocks) {
    uint32_t result = 0;
    if (data_blocks > DIRECT_COUNT) {
        result++; /* bloque indirecto simple */
        if (data_blocks > DIRECT_COUNT + POINTERS) {
            uint32_t remaining = data_blocks - DIRECT_COUNT - POINTERS;
            result++; /* raiz del indirecto doble */
            result += (remaining + POINTERS - 1) / POINTERS;
        }
    }
    return result;
}

static int copy_real_to_virtual(const char *disk, const char *source,
                                const char *virtual_name) {
    if (strlen(virtual_name) == 0 || strlen(virtual_name) >= NAME_SIZE) {
        fprintf(stderr, "Error: el nombre virtual admite maximo 27 caracteres.\n");
        return 0;
    }
    FILE *in = fopen(source, "rb");
    if (!in) { perror("No se pudo abrir el archivo origen"); return 0; }
    if (fseek(in, 0, SEEK_END) != 0) { perror("Error leyendo origen"); fclose(in); return 0; }
    long file_size = ftell(in);
    if (file_size < 0 || (uint64_t)file_size > UINT32_MAX) {
        fprintf(stderr, "Error: archivo demasiado grande.\n"); fclose(in); return 0;
    }
    rewind(in);

    uint32_t blocks = ((uint32_t)file_size + BLOCK_SIZE - 1) / BLOCK_SIZE;
    if (blocks > MAX_FILE_BLOCKS) {
        fprintf(stderr, "Error: excede la capacidad maxima de un nodo-i.\n");
        fclose(in); return 0;
    }

    FILE *fp = fopen(disk, "rb+");
    if (!fp) { perror("No se pudo abrir el disco"); fclose(in); return 0; }
    Superblock sb;
    uint32_t inode_no, dir_pos, free_blocks;
    int exists;
    if (!read_super(fp, &sb)) {
        fprintf(stderr, "Error: disco virtual invalido.\n"); goto fail;
    }
    exists = find_entry(fp, &sb, virtual_name, NULL, NULL);
    if (exists != 0) {
        fprintf(stderr, exists > 0 ? "Error: ya existe ese nombre virtual.\n" :
                                     "Error leyendo directorio.\n");
        goto fail;
    }
    if (!find_free_entry(fp, &sb, &dir_pos) ||
        !find_free_inode(fp, &sb, &inode_no)) {
        fprintf(stderr, "Error: no hay entradas o nodos-i libres.\n"); goto fail;
    }
    if (!count_free_data(fp, &sb, &free_blocks)) {
        fprintf(stderr, "Error leyendo bitmap de datos.\n"); goto fail;
    }
    uint32_t needed = blocks + index_blocks_for(blocks);
    if (needed > free_blocks) {
        fprintf(stderr, "Error: espacio insuficiente (se requieren %u bloques).\n",
                needed); goto fail;
    }

    Inode ino;
    memset(&ino, 0, sizeof(ino));
    ino.used = 1;
    ino.size_bytes = (uint32_t)file_size;
    ino.data_blocks = blocks;
    ino.created = (int64_t)time(NULL);

    unsigned char buffer[BLOCK_SIZE];
    uint32_t simple[POINTERS] = {0};
    uint32_t double_root[POINTERS] = {0};
    uint32_t level[POINTERS] = {0};
    uint32_t simple_block = 0, double_block = 0, level_block = 0;
    int ok = 1;

    for (uint32_t i = 0; i < blocks && ok; ++i) {
        uint32_t data_block;
        if (!allocate_block(fp, &sb, &data_block)) { ok = 0; break; }
        memset(buffer, 0, sizeof(buffer));
        size_t amount = (size_t)file_size - (size_t)i * BLOCK_SIZE;
        if (amount > BLOCK_SIZE) amount = BLOCK_SIZE;
        if (amount && fread(buffer, 1, amount, in) != amount) { ok = 0; break; }
        if (!write_block(fp, data_block, buffer)) { ok = 0; break; }

        if (i < DIRECT_COUNT) {
            ino.direct[i] = data_block;
        } else if (i < DIRECT_COUNT + POINTERS) {
            if (!simple_block && !allocate_block(fp, &sb, &simple_block)) {
                ok = 0; break;
            }
            simple[i - DIRECT_COUNT] = data_block;
        } else {
            uint32_t offset = i - DIRECT_COUNT - POINTERS;
            uint32_t outer = offset / POINTERS;
            uint32_t inner = offset % POINTERS;
            if (!double_block && !allocate_block(fp, &sb, &double_block)) {
                ok = 0; break;
            }
            if (!level_block || inner == 0) {
                if (level_block) {
                    if (!write_block(fp, double_root[outer - 1], level)) { ok = 0; break; }
                }
                if (!allocate_block(fp, &sb, &level_block)) { ok = 0; break; }
                double_root[outer] = level_block;
                memset(level, 0, sizeof(level));
            }
            level[inner] = data_block;
            if (inner == POINTERS - 1 || i == blocks - 1) {
                if (!write_block(fp, level_block, level)) { ok = 0; break; }
            }
        }
    }

    if (ok && simple_block) {
        ino.indirect_simple = simple_block;
        ok = write_block(fp, simple_block, simple);
    }
    if (ok && double_block) {
        ino.indirect_double = double_block;
        ok = write_block(fp, double_block, double_root);
    }
    if (ok) ok = write_inode(fp, &sb, inode_no, &ino);
    if (ok) ok = inode_bit(fp, inode_no, 1);
    if (ok) {
        DirEntry entry;
        memset(&entry, 0, sizeof(entry));
        strcpy(entry.name, virtual_name);
        entry.inode_number = inode_no;
        ok = write_entry(fp, &sb, dir_pos, &entry);
    }
    if (ok) {
        if (sb.free_inodes) sb.free_inodes--;
        if (sb.free_data_blocks >= needed) sb.free_data_blocks -= needed;
        ok = write_super(fp, &sb) && fflush(fp) == 0;
    }
    if (!ok) {
        fprintf(stderr, "Error al almacenar el archivo. El disco puede requerir revision.\n");
        fclose(in); fclose(fp); return 0;
    }
    printf("Archivo '%s' copiado al VFS (%ld bytes, %u bloques de datos, %u de indices).\n",
           virtual_name, file_size, blocks, index_blocks_for(blocks));
    fclose(in); fclose(fp);
    return 1;

fail:
    fclose(in); fclose(fp); return 0;
}

static int get_data_block(FILE *fp, const Inode *ino, uint32_t index,
                          uint32_t *result) {
    if (index >= ino->data_blocks) return 0;
    if (index < DIRECT_COUNT) {
        *result = ino->direct[index]; return *result != 0;
    }
    index -= DIRECT_COUNT;
    if (index < POINTERS) {
        uint32_t pointers[POINTERS];
        if (!ino->indirect_simple ||
            !read_block(fp, ino->indirect_simple, pointers)) return 0;
        *result = pointers[index]; return *result != 0;
    }
    index -= POINTERS;
    uint32_t root[POINTERS], second[POINTERS];
    uint32_t outer = index / POINTERS, inner = index % POINTERS;
    if (outer >= POINTERS || !ino->indirect_double ||
        !read_block(fp, ino->indirect_double, root) || !root[outer] ||
        !read_block(fp, root[outer], second)) return 0;
    *result = second[inner];
    return *result != 0;
}

static int copy_virtual_to_real(const char *disk, const char *virtual_name,
                                const char *destination) {
    FILE *fp = fopen(disk, "rb");
    if (!fp) { perror("No se pudo abrir el disco"); return 0; }
    Superblock sb;
    if (!read_super(fp, &sb)) {
        fprintf(stderr, "Error: disco virtual invalido.\n"); fclose(fp); return 0;
    }
    DirEntry entry;
    int found = find_entry(fp, &sb, virtual_name, &entry, NULL);
    if (found != 1) {
        fprintf(stderr, found == 0 ? "Error: archivo virtual no encontrado.\n" :
                                     "Error leyendo directorio.\n");
        fclose(fp); return 0;
    }
    Inode ino;
    if (!read_inode(fp, &sb, entry.inode_number, &ino) || !ino.used) {
        fprintf(stderr, "Error: nodo-i invalido.\n"); fclose(fp); return 0;
    }
    FILE *out = fopen(destination, "wb");
    if (!out) { perror("No se pudo crear destino"); fclose(fp); return 0; }

    unsigned char buffer[BLOCK_SIZE];
    uint32_t remaining = ino.size_bytes;
    int ok = 1;
    for (uint32_t i = 0; i < ino.data_blocks && remaining && ok; ++i) {
        uint32_t block;
        size_t amount = remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
        if (!get_data_block(fp, &ino, i, &block) ||
            !read_block(fp, block, buffer) ||
            fwrite(buffer, 1, amount, out) != amount) ok = 0;
        remaining -= (uint32_t)amount;
    }
    if (remaining != 0) ok = 0;
    if (fclose(out) != 0) ok = 0;
    fclose(fp);
    if (!ok) {
        fprintf(stderr, "Error al extraer el archivo; salida posiblemente incompleta.\n");
        return 0;
    }
    printf("Archivo '%s' extraido correctamente (%u bytes).\n",
           virtual_name, ino.size_bytes);
    return 1;
}

static int delete_virtual_file(const char *disk, const char *name) {
    FILE *fp = fopen(disk, "rb+");
    if (!fp) { perror("No se pudo abrir el disco"); return 0; }
    Superblock sb;
    if (!read_super(fp, &sb)) {
        fprintf(stderr, "Error: disco virtual invalido.\n"); fclose(fp); return 0;
    }
    DirEntry entry;
    uint32_t pos;
    int found = find_entry(fp, &sb, name, &entry, &pos);
    if (found != 1) {
        fprintf(stderr, found == 0 ? "Error: archivo no encontrado.\n" :
                                     "Error leyendo directorio.\n");
        fclose(fp); return 0;
    }
    Inode ino;
    if (!read_inode(fp, &sb, entry.inode_number, &ino) || !ino.used) {
        fprintf(stderr, "Error: nodo-i invalido.\n"); fclose(fp); return 0;
    }

    int ok = 1;
    for (uint32_t i = 0; i < DIRECT_COUNT && i < ino.data_blocks; ++i)
        if (ino.direct[i]) ok = release_block(fp, &sb, ino.direct[i]) && ok;

    if (ino.indirect_simple) {
        uint32_t pointers[POINTERS];
        if (!read_block(fp, ino.indirect_simple, pointers)) ok = 0;
        else {
            uint32_t amount = ino.data_blocks > DIRECT_COUNT ?
                ino.data_blocks - DIRECT_COUNT : 0;
            if (amount > POINTERS) amount = POINTERS;
            for (uint32_t i = 0; i < amount; ++i)
                if (pointers[i]) ok = release_block(fp, &sb, pointers[i]) && ok;
        }
        ok = release_block(fp, &sb, ino.indirect_simple) && ok;
    }

    if (ino.indirect_double) {
        uint32_t root[POINTERS];
        if (!read_block(fp, ino.indirect_double, root)) ok = 0;
        else {
            uint32_t remaining = ino.data_blocks > DIRECT_COUNT + POINTERS ?
                ino.data_blocks - DIRECT_COUNT - POINTERS : 0;
            uint32_t levels = (remaining + POINTERS - 1) / POINTERS;
            for (uint32_t j = 0; j < levels; ++j) {
                uint32_t second[POINTERS];
                uint32_t amount = remaining > POINTERS ? POINTERS : remaining;
                if (root[j] && read_block(fp, root[j], second)) {
                    for (uint32_t k = 0; k < amount; ++k)
                        if (second[k]) ok = release_block(fp, &sb, second[k]) && ok;
                    ok = release_block(fp, &sb, root[j]) && ok;
                } else ok = 0;
                remaining -= amount;
            }
        }
        ok = release_block(fp, &sb, ino.indirect_double) && ok;
    }

    if (!ok) {
        fprintf(stderr, "Error liberando bloques; no se completara la eliminacion.\n");
        fclose(fp); return 0;
    }

    memset(&ino, 0, sizeof(ino));
    DirEntry empty;
    memset(&empty, 0, sizeof(empty));
    ok = write_inode(fp, &sb, entry.inode_number, &ino) &&
         inode_bit(fp, entry.inode_number, 0) &&
         write_entry(fp, &sb, pos, &empty);
    uint32_t free_blocks;
    if (ok && count_free_data(fp, &sb, &free_blocks)) {
        sb.free_data_blocks = free_blocks;
        sb.free_inodes++;
        ok = write_super(fp, &sb) && fflush(fp) == 0;
    } else ok = 0;
    fclose(fp);
    if (!ok) { fprintf(stderr, "Error actualizando metadatos.\n"); return 0; }
    printf("Archivo '%s' eliminado; sus bloques e indices fueron liberados.\n", name);
    return 1;
}

static void print_time(int64_t stamp) {
    time_t value = (time_t)stamp;
    struct tm *tm_info = localtime(&value);
    char text[32];
    if (tm_info && strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", tm_info))
        printf("%s", text);
    else printf("desconocida");
}

static int list_files(const char *disk) {
    FILE *fp = fopen(disk, "rb");
    if (!fp) { perror("No se pudo abrir el disco"); return 0; }
    Superblock sb;
    if (!read_super(fp, &sb)) {
        fprintf(stderr, "Error: disco virtual invalido.\n"); fclose(fp); return 0;
    }
    printf("%-27s %7s %12s %12s %12s %20s\n",
           "Nombre", "Nodo-i", "Tamano(bytes)", "Bloques datos",
           "Bloques indices", "Fecha de creacion");
    printf("---------------------------------------------------------------------------------------------------------------\n");
    DirEntry entry;
    uint32_t active = 0;
    for (uint32_t i = 0; i < DIR_COUNT; ++i) {
        long off = (long)((uint64_t)sb.root_start * BLOCK_SIZE +
                          (uint64_t)i * sizeof(DirEntry));
        if (fseek(fp, off, SEEK_SET) != 0 ||
            fread(&entry, 1, sizeof(entry), fp) != sizeof(entry)) {
            fclose(fp); return 0;
        }
        if (!entry.name[0]) continue;
        Inode ino;
        if (!read_inode(fp, &sb, entry.inode_number, &ino) || !ino.used) {
            fprintf(stderr, "Advertencia: entrada '%s' con nodo-i invalido.\n",
                    entry.name); continue;
        }
        printf("%-27s %7u %12u %12u %12u ",
               entry.name, entry.inode_number, ino.size_bytes,
               ino.data_blocks, index_blocks_for(ino.data_blocks));
        print_time(ino.created);
        putchar('\n');
        ++active;
    }
    uint32_t free_data = 0;
    if (!count_free_data(fp, &sb, &free_data)) {
        fclose(fp); return 0;
    }
    printf("\nArchivos activos: %u\n", active);
    printf("Nodos-i libres/totales: %u/%u\n", sb.free_inodes, sb.total_inodes);
    printf("Bloques de datos libres/totales: %u/%u\n",
           free_data, sb.total_blocks - sb.data_start);
    printf("Espacio disponible: %u bytes (%.2f KB)\n",
           free_data * BLOCK_SIZE, (double)free_data);
    fclose(fp);
    return 1;
}

static void usage(const char *program) {
    printf("Uso:\n");
    printf("  %s formatear <archivo_disco> <tamano_MB> [-f]\n", program);
    printf("  %s copiar rv <archivo_disco> <archivo_real> <nombre_virtual>\n", program);
    printf("  %s copiar vr <archivo_disco> <nombre_virtual> <archivo_real>\n", program);
    printf("  %s borrar <archivo_disco> <nombre_virtual>\n", program);
    printf("  %s listar <archivo_disco>\n", program);
}

int main(int argc, char *argv[]) {
    if (argc < 2) { usage(argv[0]); return EXIT_FAILURE; }

    if (strcmp(argv[1], "formatear") == 0) {
        if (argc != 4 && argc != 5) { usage(argv[0]); return EXIT_FAILURE; }
        char *end = NULL;
        unsigned long size = strtoul(argv[3], &end, 10);
        if (!end || *end || size > UINT32_MAX) {
            fprintf(stderr, "Error: tamano_MB debe ser un entero positivo.\n");
            return EXIT_FAILURE;
        }
        int force = argc == 5 && strcmp(argv[4], "-f") == 0;
        if (argc == 5 && !force) { usage(argv[0]); return EXIT_FAILURE; }
        return format_disk(argv[2], (uint32_t)size, force) ?
               EXIT_SUCCESS : EXIT_FAILURE;
    }

    if (strcmp(argv[1], "copiar") == 0) {
        if (argc != 6) { usage(argv[0]); return EXIT_FAILURE; }
        if (strcmp(argv[2], "rv") == 0)
            return copy_real_to_virtual(argv[3], argv[4], argv[5]) ?
                   EXIT_SUCCESS : EXIT_FAILURE;
        if (strcmp(argv[2], "vr") == 0)
            return copy_virtual_to_real(argv[3], argv[4], argv[5]) ?
                   EXIT_SUCCESS : EXIT_FAILURE;
        usage(argv[0]); return EXIT_FAILURE;
    }

    if (strcmp(argv[1], "borrar") == 0) {
        if (argc != 4) { usage(argv[0]); return EXIT_FAILURE; }
        return delete_virtual_file(argv[2], argv[3]) ?
               EXIT_SUCCESS : EXIT_FAILURE;
    }

    if (strcmp(argv[1], "listar") == 0) {
        if (argc != 3) { usage(argv[0]); return EXIT_FAILURE; }
        return list_files(argv[2]) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    usage(argv[0]);
    return EXIT_FAILURE;
}
