"""Streaming reader for uncompressed RPak v8 files (retail S30 paks decompressed with RSX).

Header and tables are read once; page bytes are read from the file on demand, so a 1.5 GB pak
costs its asset table (about 80 bytes per asset) in memory, not the whole file.
"""
import os
import struct

HDR = 0x80
ASSET = 80


def _u16(b, o):
	return struct.unpack_from('<H', b, o)[0]


def _u32(b, o):
	return struct.unpack_from('<I', b, o)[0]


def _u64(b, o):
	return struct.unpack_from('<Q', b, o)[0]


def fcc_str(v):
	return struct.pack('<I', v).decode('latin1')


def _strings(blob):
	return [s.decode('latin1') for s in blob.split(b'\0')[:-1]] if blob else []


class Asset:
	__slots__ = ('guid', 'unk0', 'head', 'cpu', 'star', 'optstar', 'page_end', 'idc', 'dep_idx', 'use_idx',
	             'dep_cnt', 'use_cnt', 'use_hi', 'head_size', 'version', 'type', 'uses', 'dependents')

	def fourcc(self):
		return fcc_str(self.type)


class StreamPak:
	def __init__(self, path):
		self.path = path
		self.f = open(path, 'rb')
		self.size = os.fstat(self.f.fileno()).st_size
		d = self._read(0, HDR)
		if _u16(d, 4) != 8:
			raise ValueError('not an RPak v8')
		if _u16(d, 6) & 0x300:
			raise ValueError('compressed pak; decompress first (rsx -decompresspak)')
		sp, osp, slabs, pc = _u16(d, 0x48), _u16(d, 0x4A), _u16(d, 0x4C), _u16(d, 0x4E)
		ptrc, ac, usec, depc = _u32(d, 0x54), _u32(d, 0x58), _u32(d, 0x5C), _u32(d, 0x60)
		u7, u8, e74 = _u32(d, 0x64), _u32(d, 0x68), _u32(d, 0x74)
		o = HDR
		self.starpaks = _strings(self._read(o, sp))
		o += sp
		self.opt_starpaks = _strings(self._read(o, osp))
		o += osp
		self.slabs = [list(struct.unpack_from('<iiQ', self._read(o + 16 * i, 16))) for i in range(slabs)]
		o += 16 * slabs
		self.page_hdrs = [list(struct.unpack_from('<iii', self._read(o + 12 * i, 12))) for i in range(pc)]
		o += 12 * pc
		o += 8 * ptrc
		ao = o
		o += ASSET * ac
		uses_raw = self._read(o, 8 * usec)
		uses = [struct.unpack_from('<II', uses_raw, 8 * i) for i in range(usec)]
		o += 8 * usec
		deps_raw = self._read(o, 4 * depc)
		deps = [_u32(deps_raw, 4 * i) for i in range(depc)]
		o += 4 * depc
		o += u7 * 4 + u8 + e74
		table = self._read(ao, ASSET * ac)
		self.assets = []
		for i in range(ac):
			b = ASSET * i
			a = Asset()
			a.guid = _u64(table, b)
			a.unk0 = table[b + 8:b + 16]
			a.head = struct.unpack_from('<II', table, b + 16)
			a.cpu = struct.unpack_from('<II', table, b + 24)
			a.star = _u64(table, b + 32)
			a.optstar = _u64(table, b + 40)
			a.page_end, a.idc = struct.unpack_from('<Hh', table, b + 48)
			a.dep_idx, a.use_idx, a.dep_cnt, a.use_cnt, a.head_size, a.version, a.type = struct.unpack_from('<7I', table, b + 52)
			a.use_hi = a.use_cnt >> 16
			a.use_cnt &= 0xFFFF
			a.uses = [uses[k] for k in range(a.use_idx, a.use_idx + a.use_cnt)]
			a.dependents = [deps[k] for k in range(a.dep_idx, a.dep_idx + a.dep_cnt)]
			self.assets.append(a)
		self.page_off = self._page_offsets(o)

	def _read(self, off, n):
		self.f.seek(off)
		data = self.f.read(n)
		if len(data) != n:
			raise ValueError('short read at 0x%X in %s' % (off, self.path))
		return data

	def _page_offsets(self, o):
		"""Contiguous pages for repak paks, slab-aligned for decompressed retail paks; the one that ends at EOF wins."""
		for aligned in (False, True):
			offs, cur = [], o
			for slab, align, size in self.page_hdrs:
				if aligned and align:
					cur = (cur + align - 1) // align * align
				offs.append(cur)
				cur += size
			if cur == self.size:
				return offs
		raise ValueError('page data does not match the page table')

	def page_size(self, p):
		return self.page_hdrs[p][2]

	def at(self, ptr, n):
		p, off = ptr
		if off + n > self.page_size(p):
			raise ValueError('read past page %d (off 0x%X, n 0x%X)' % (p, off, n))
		return self._read(self.page_off[p] + off, n)

	def u32(self, ptr, off=0):
		return _u32(self.at((ptr[0], ptr[1] + off), 4), 0)

	def u64_at(self, ptr, off=0):
		return _u64(self.at((ptr[0], ptr[1] + off), 8), 0)

	def by_guid(self):
		return {a.guid: a for a in self.assets}
