// mc:/ — a minimal devoptab over the GameCube memory card (slot A), so the
// game's userfiles (gta_vc.set, reVC.ini, the save slots) live on the card
// like a retail GC title's would.
//
// Reading: a file opened read-only is streamed from the card one sector at a
// time through a single 8KB cache, so listing the save slots costs 8KB of
// heap, not 200KB. (When the pause menu first lists them, the heap is so
// fragmented that allocating a whole save failed even with ~800KB "free".)
//
// Writing: whole-file semantics. The file is collected in RAM, one 8KB
// allocation per card sector rather than one contiguous block, and flushed to
// the card on close.
//
// The card is always read and written a whole sector per call. Reading it in
// 512-byte pieces returns wrong data for most sectors even though every call
// reports success.

#include <gccore.h>
#include <ogc/card.h>
#include <ogc/system.h>
#include <sys/iosupport.h>
#include <sys/errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <malloc.h>

enum {
	MC_MAXSIZE   = 256*1024,
	MC_MINSECTOR = 8192,
	MC_MAXCHUNKS = MC_MAXSIZE / MC_MINSECTOR
};

// After every save, read the file back from the card and compare it with RAM.
// It catches a bad write immediately but adds about a second to each save;
// set to 0 once saving is known to be reliable.
#define MC_VERIFY_WRITES 0

typedef struct {
	char       name[CARD_FILENAMELEN];
	u8        *chunk[MC_MAXCHUNKS]; // writers: chunk[i] holds file bytes [i*sector, (i+1)*sector)
	card_file  cf;                  // readers: the card file stays open while we stream from it
	u8        *cache;               // readers: the sector last read
	u32        cacheIdx;
	int        demand;              // 1 = read-only, sectors come straight from the card
	u32        size;                // valid bytes
	u32        pos;
	int        dirty;
	int        writable;
} McFile;

static u8 cardWork[CARD_WORKAREA_SIZE] ATTRIBUTE_ALIGN(32);
static int cardMounted;
static u32 cardSector;

static int mcMount(void)
{
	if(cardMounted)
		return 1;
	CARD_Init("GRVC", "01");
	// A couple of tries: the card firmware needs a beat after power-on.
	for(int i = 0; i < 3; i++){
		if(CARD_Mount(CARD_SLOTA, cardWork, NULL) >= 0){
			CARD_GetSectorSize(CARD_SLOTA, &cardSector);
			if(cardSector == 0) cardSector = 8192;
			if(cardSector < MC_MINSECTOR || cardSector > MC_MAXSIZE){
				printf("mc: unsupported sector size %u\n", cardSector);
				return 0;
			}
			cardMounted = 1;
			printf("mc: slot A mounted, sector %u\n", cardSector);
			return 1;
		}
	}
	printf("mc: slot A mount FAILED\n");
	return 0;
}

// basename after "mc:/"; CARD names are flat
static const char *mcName(const char *path)
{
	const char *p = strrchr(path, '/');
	p = p ? p + 1 : path;
	const char *c = strrchr(p, ':');
	return c ? c + 1 : p;
}

static void mcFreeChunks(McFile *f)
{
	for(u32 i = 0; i < MC_MAXCHUNKS; i++){
		if(f->chunk[i]){
			free(f->chunk[i]);
			f->chunk[i] = NULL;
		}
	}
}

// Writers: the sector holding chunk 'idx', allocated (zeroed) on first use.
// NULL when the heap has no room for it.
static u8 *mcChunk(McFile *f, u32 idx)
{
	if(idx >= MC_MAXSIZE / cardSector)
		return NULL;
	if(f->chunk[idx] == NULL){
		u8 *p = (u8*)memalign(32, cardSector);
		if(p == NULL)
			return NULL;
		memset(p, 0, cardSector);
		f->chunk[idx] = p;
	}
	return f->chunk[idx];
}

// The contents of sector 'idx', or NULL if it cannot be had. For writers that
// is the RAM copy (NULL if that sector was never written); for readers it is
// the cache, refilled from the card when another sector is wanted.
static const u8 *mcSector(McFile *f, u32 idx)
{
	if(!f->demand)
		return idx < MC_MAXCHUNKS ? f->chunk[idx] : NULL;
	if(f->cacheIdx != idx){
		if(CARD_Read(&f->cf, f->cache, cardSector, idx * cardSector) < 0){
			f->cacheIdx = 0xFFFFFFFFu;
			return NULL;
		}
		f->cacheIdx = idx;
	}
	return f->cache;
}

static int mcIsSave(const McFile *f)
{
	return strncmp(f->name, "GTAVCsf", 7) == 0;
}

static int mc_open(struct _reent *r, void *fd, const char *path, int flags, int mode)
{
	(void)mode;
	McFile *f = (McFile*)fd;
	memset(f, 0, sizeof(*f));
	f->cacheIdx = 0xFFFFFFFFu;
	if(!mcMount()){ r->_errno = EIO; return -1; }
	strncpy(f->name, mcName(path), sizeof(f->name)-1);
	f->writable = (flags & (O_WRONLY|O_RDWR)) != 0;
	int truncating = f->writable && (flags & O_TRUNC);

	int have = CARD_Open(CARD_SLOTA, f->name, &f->cf) >= 0;

	if(have && !f->writable){
		// Read-only: stream from the card, one sector in memory.
		f->demand = 1;
		f->cache = (u8*)memalign(32, cardSector);
		if(f->cache == NULL){
			printf("MC ERROR: open %s: no memory for the sector cache\n", f->name);
			CARD_Close(&f->cf);
			r->_errno = ENOMEM;
			return -1;
		}
		f->size = (u32)f->cf.len > MC_MAXSIZE ? MC_MAXSIZE : (u32)f->cf.len;
		if(strcmp(f->name, "reVC.ini") == 0){
			while(f->size){
				const u8 *c = mcSector(f, (f->size - 1) / cardSector);
				if(c == NULL){ f->size = 0; break; }
				if(c[(f->size - 1) % cardSector] != 0) break;
				f->size--;
			}
		}
		return 0;
	}

	if(have && !truncating){
		// Writer that keeps the old contents: load the whole file.
		u32 len = (u32)f->cf.len > MC_MAXSIZE ? MC_MAXSIZE : (u32)f->cf.len;
		u32 need = (len + cardSector - 1) / cardSector;
		for(u32 i = 0; i < need; i++){
			if(mcChunk(f, i) == NULL){
				printf("MC ERROR: open %s: no memory for sector %u of %u\n",
				       f->name, i, need);
				mcFreeChunks(f);
				CARD_Close(&f->cf);
				r->_errno = ENOMEM;
				return -1;
			}
		}
		u32 got = 0;
		for(u32 off = 0; off < len; off += cardSector){
			int result = CARD_Read(&f->cf, f->chunk[off / cardSector], cardSector, off);
			if(result < 0){
				printf("MC ERROR: CARD_Read FAILED file=%s offset=%u result=%d\n",
				       f->name, off, result);
				break;
			}
			got = off + cardSector;
		}
		CARD_Close(&f->cf);
		// A failed sector read leaves the tail unwritten: report only the
		// bytes actually read, so a corrupt card file looks SHORT to the
		// game (LoadSettings' header/version check then falls back to
		// defaults) instead of valid-length with a garbage tail.
		f->size = got < len ? got : len;
		if(strcmp(f->name, "reVC.ini") == 0)
			while(f->size && f->chunk[(f->size-1) / cardSector][(f->size-1) % cardSector] == 0)
				f->size--;
	}else if(have){
		// Opened to be rewritten from scratch: the old contents are not needed.
		CARD_Close(&f->cf);
	}else if(!f->writable){
		r->_errno = ENOENT;
		return -1;
	}

	if(flags & O_APPEND)
		f->pos = f->size;
	return 0;
}

static int mc_close(struct _reent *r, void *fd)
{
	McFile *f = (McFile*)fd;
	int ret = 0;

	if(f->demand){
		CARD_Close(&f->cf);
		free(f->cache);
		f->cache = NULL;
		return 0;
	}

	if(f->dirty && f->writable && cardMounted){
		u32 padded = (f->size + cardSector - 1) / cardSector * cardSector;
		if(padded == 0) padded = cardSector;
		u32 nsec = padded / cardSector;

		if(mcIsSave(f)){
			printf("MC CLOSE: file=%s size=%u padded=%u sectors=%u sector=%u\n",
			       f->name, f->size, padded, nsec, cardSector);
		}

		// Every sector of the card file has to exist, even if only to be zero.
		for(u32 i = 0; i < nsec; i++){
			if(mcChunk(f, i) == NULL){
				printf("MC ERROR: close %s: no memory for sector %u of %u\n",
				       f->name, i, nsec);
				r->_errno = ENOMEM; ret = -1;
				goto out;
			}
		}
		// Nothing but zeros after the last valid byte.
		if(f->size % cardSector)
			memset(f->chunk[f->size / cardSector] + f->size % cardSector, 0,
			       cardSector - f->size % cardSector);
		for(u32 i = (f->size + cardSector - 1) / cardSector; i < nsec; i++)
			memset(f->chunk[i], 0, cardSector);

		card_file cf;
		int have = CARD_Open(CARD_SLOTA, f->name, &cf) >= 0;
		if(have && (u32)cf.len != padded){
			CARD_Close(&cf);
			CARD_Delete(CARD_SLOTA, f->name);
			have = 0;
		}
		if(!have){
			if(CARD_Create(CARD_SLOTA, f->name, padded, &cf) < 0){
				printf("mc: create %s (%u) failed\n", f->name, padded);
				r->_errno = ENOSPC; ret = -1;
				goto out;
			}
		}
		for(u32 i = 0; i < nsec && ret == 0; i++)
			if(CARD_Write(&cf, f->chunk[i], cardSector, i * cardSector) < 0){
				r->_errno = EIO; ret = -1;
			}

#if MC_VERIFY_WRITES
		// Read every sector back from the card and compare it with RAM.
		if(ret == 0 && mcIsSave(f)){
			u8 *vb = (u8*)memalign(32, cardSector);
			if(vb == NULL){
				printf("MC VERIFY: no memory for the check buffer\n");
			}else{
				u32 bad = 0;
				for(u32 i = 0; i < nsec; i++){
					int rc = CARD_Read(&cf, vb, cardSector, i * cardSector);
					if(rc < 0){
						printf("MC VERIFY: sector %u read error %d\n", i, rc);
						bad++;
					}else if(memcmp(vb, f->chunk[i], cardSector) != 0){
						u32 d = 0;
						while(vb[d] == f->chunk[i][d]) d++;
						if(bad < 5)
							printf("MC VERIFY: sector %u DIFFERS at +%u (card=%02X ram=%02X)\n",
							       i, d, vb[d], f->chunk[i][d]);
						bad++;
					}
				}
				printf("MC VERIFY: %u of %u sectors differ from RAM\n", bad, nsec);
				if(bad)
					ret = -1, r->_errno = EIO;
				free(vb);
			}
		}
#endif
		CARD_Close(&cf);
		printf("mc: %s %s (%u bytes)\n", f->name, ret == 0 ? "saved" : "write failed", f->size);
	}
out:
	mcFreeChunks(f);
	return ret;
}

static ssize_t mc_write(struct _reent *r, void *fd, const char *buf, size_t len)
{
	McFile *f = (McFile*)fd;
	if(!f->writable){ r->_errno = EBADF; return -1; }
	if(f->pos >= MC_MAXSIZE)
		len = 0;
	else if(f->pos + len > MC_MAXSIZE)
		len = MC_MAXSIZE - f->pos;

	size_t done = 0;
	while(done < len){
		u32 p = f->pos + (u32)done;
		u8 *c = mcChunk(f, p / cardSector);
		if(c == NULL){
			printf("MC ERROR: no memory for sector %u file=%s pos=%u len=%u\n",
			       p / cardSector, f->name, f->pos, (unsigned)len);
			if(done == 0){
				r->_errno = ENOMEM;
				return -1;
			}
			break;      // short write; the retry for the rest reports the error
		}
		size_t off = p % cardSector;
		size_t n = cardSector - off;
		if(n > len - done) n = len - done;
		memcpy(c + off, buf + done, n);
		done += n;
	}

	f->pos += (u32)done;
	if(f->pos > f->size) f->size = f->pos;
	if(done) f->dirty = 1;
	return (ssize_t)done;
}

static ssize_t mc_read(struct _reent *r, void *fd, char *buf, size_t len)
{
	McFile *f = (McFile*)fd;
	if(f->pos >= f->size) return 0;
	if(f->pos + len > f->size) len = f->size - f->pos;

	size_t done = 0;
	while(done < len){
		u32 p = f->pos + (u32)done;
		u32 idx = p / cardSector;
		size_t off = p % cardSector;
		size_t n = cardSector - off;
		if(n > len - done) n = len - done;
		const u8 *c = mcSector(f, idx);
		if(c){
			memcpy(buf + done, c + off, n);
		}else if(f->demand){
			// The card refused this sector. Make the file look short from
			// here on, as a corrupt file would, instead of inventing data.
			printf("MC ERROR: read %s sector %u failed\n", f->name, idx);
			f->size = idx * cardSector;
			if(done == 0){
				r->_errno = EIO;
				return -1;
			}
			break;
		}else{
			memset(buf + done, 0, n);   // hole left by a seek past the end
		}
		done += n;
	}
	f->pos += (u32)done;
	return (ssize_t)done;
}

static off_t mc_seek(struct _reent *r, void *fd, off_t pos, int dir)
{
	McFile *f = (McFile*)fd;
	off_t base = dir == SEEK_SET ? 0 : dir == SEEK_CUR ? (off_t)f->pos : (off_t)f->size;
	off_t np = base + pos;
	if(np < 0 || np > (off_t)MC_MAXSIZE){ r->_errno = EINVAL; return -1; }
	f->pos = (u32)np;
	return np;
}

static int mc_fstat(struct _reent *r, void *fd, struct stat *st)
{
	(void)r;
	McFile *f = (McFile*)fd;
	memset(st, 0, sizeof(*st));
	st->st_size = f->size;
	st->st_mode = S_IFREG;
	return 0;
}

static int mc_stat(struct _reent *r, const char *path, struct stat *st)
{
	if(!mcMount()){ r->_errno = EIO; return -1; }
	card_file cf;
	if(CARD_Open(CARD_SLOTA, mcName(path), &cf) < 0){
		r->_errno = ENOENT; return -1;
	}
	memset(st, 0, sizeof(*st));
	st->st_size = cf.len;
	st->st_mode = S_IFREG;
	CARD_Close(&cf);
	return 0;
}

static int mc_unlink(struct _reent *r, const char *path)
{
	if(!mcMount()){ r->_errno = EIO; return -1; }
	if(CARD_Delete(CARD_SLOTA, mcName(path)) < 0){
		r->_errno = ENOENT; return -1;
	}
	return 0;
}

static const devoptab_t dotab_mc = {
	.name = "mc",
	.structSize = sizeof(McFile),
	.open_r = mc_open, .close_r = mc_close, .write_r = mc_write,
	.read_r = mc_read, .seek_r = mc_seek, .fstat_r = mc_fstat,
	.stat_r = mc_stat, .unlink_r = mc_unlink,
};

int GcCardMountDevice(void)
{
	if(FindDevice("mc:") >= 0)
		return 1;
	return AddDevice(&dotab_mc) >= 0;
}