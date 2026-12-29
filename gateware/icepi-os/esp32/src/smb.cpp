/* SMB 2.1 客户端，只够列目录和读文件。结构和编号见微软的 MS-SMB2、MS-NLMP、MS-SRVS */
#include "smb.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define HEAD     64    /* SMB2 包头 */
#define DATA_MAX 16384 /* 一次最多取这么多内容 */
#define TIMEOUT  5     /* 秒 */

enum { NEGOTIATE = 0, SESSION = 1, TREE = 3, CREATE = 5, READ = 8, IOCTL = 11, QUERY_DIR = 14 };

enum : uint32_t {
	OK_          = 0,
	WAITING      = 0x00000103,
	NO_MORE      = 0x80000006,
	MORE         = 0xC0000016, /* 登录还有下一步 */
	IS_DIR       = 0xC00000BA,
	NO_FILE      = 0xC0000034,
	NO_PATH      = 0xC000003A,
	BAD_NETNAME  = 0xC00000CC,
	DENIED       = 0xC0000022,
	LOGON_FAILED = 0xC000006D,
	STOPPED      = 0xFFFFFFFE, /* 调用者要求停下 */
	LOCAL_ERROR  = 0xFFFFFFFF, /* 网络断开或应答不合格式 */
};

uint16_t smb_port = 445;

static uint8_t  tx[2048], rx[DATA_MAX + 512];
static uint32_t tx_len, rx_len, tree;
static uint64_t session, message;
static uint8_t  file_id[16];
static int      sock;

/* ---------------------------------------------------------------- 组包和取数，都是小端 */

static void put(uint64_t v, int n)
{
	for (; n-- && tx_len < sizeof(tx); v >>= 8)
		tx[tx_len++] = v;
}

static void put_bytes(const void *p, uint32_t n)
{
	for (const uint8_t *b = (const uint8_t *)p; n--; b++)
		put(*b, 1);
}

/* 从 rx 的 at 处取 n 字节；越界时得 0 */
static uint64_t take(uint32_t at, int n)
{
	uint64_t v = 0;
	if (at > rx_len || rx_len - at < (uint32_t)n)
		return 0;
	while (n--)
		v = v << 8 | rx[at + n];
	return v;
}

/* UTF-8 转 UTF-16，'/' 换成 '\\'，返回字节数 */
static uint32_t put_utf16(const char *s)
{
	uint32_t from = tx_len;

	while (*s) {
		uint8_t  c = *s++;
		int      more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
		uint32_t u = more ? c & (0x3F >> more) : c;

		while (more-- && *s)
			u = u << 6 | (*s++ & 0x3F);
		if (u >= 0x10000) {
			put(0xD800 | (u - 0x10000) >> 10, 2);
			u = 0xDC00 | (u & 0x3FF);
		}
		put(u == '/' ? '\\' : u, 2);
	}
	return tx_len - from;
}

/* rx 里 at 处 n 字节的 UTF-16 转 UTF-8；放不下返回 false */
static bool take_utf16(uint32_t at, uint32_t n, char *out, uint32_t size)
{
	uint32_t len = 0;

	if (at > rx_len || n > rx_len - at)
		return false;
	for (uint32_t end = at + (n & ~1u); at < end; at += 2) {
		uint32_t u = take(at, 2);

		if (u >= 0xD800 && u < 0xDC00 && at + 4 <= end) {
			u = 0x10000 + ((u & 0x3FF) << 10) + (take(at + 2, 2) & 0x3FF);
			at += 2;
		}
		if (!u)
			break;
		int more = u >= 0x10000 ? 3 : u >= 0x800 ? 2 : u >= 0x80 ? 1 : 0;
		if (len + more + 1 >= size)
			return false;
		out[len++] = more ? (0xFF00 >> (more + 1) & 0xFF) | u >> 6 * more : u;
		while (more--)
			out[len++] = 0x80 | (u >> 6 * more & 0x3F);
	}
	out[len] = 0;
	return true;
}

/* ---------------------------------------------------------------- 收发 */

static bool open_socket(const char *ip)
{
	sockaddr_in a  = {};
	timeval     tv = {TIMEOUT, 0};
	int         error = -1;
	socklen_t   n     = sizeof(error);
	fd_set      set;

	a.sin_family = AF_INET;
	a.sin_port   = htons(smb_port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1 || (sock = socket(AF_INET, SOCK_STREAM, 0)) < 0)
		return false;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	int flags = fcntl(sock, F_GETFL, 0);
	fcntl(sock, F_SETFL, flags | O_NONBLOCK); /* 主机关机时不要等太久 */
	connect(sock, (sockaddr *)&a, sizeof(a));
	FD_ZERO(&set);
	FD_SET(sock, &set);
	if (select(sock + 1, nullptr, &set, nullptr, &tv) == 1)
		getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &n);
	fcntl(sock, F_SETFL, flags);
	if (error)
		close(sock);
	return !error;
}

static bool receive(uint8_t *p, uint32_t n)
{
	while (n) {
		int k = recv(sock, p, n, 0);
		if (k <= 0)
			return false;
		p += k;
		n -= k;
	}
	return true;
}

static void begin(int command)
{
	tx_len = 4; /* 前面留给长度 */
	put(0x424D53FE, 4);
	put(HEAD, 2);
	put(0, 6);
	put(command, 2);
	put(8, 2); /* 申请的信用数，一问一答够用 */
	put(0, 8);
	put(message++, 8);
	put(0, 4);
	put(tree, 4);
	put(session, 8);
	put(0, 8);
	put(0, 8);
}

/* 发出 tx，等到应答放在 rx，返回状态码 */
static uint32_t exchange(void)
{
	uint32_t status;
	uint8_t  head[4];

	if (tx_len >= sizeof(tx))
		return LOCAL_ERROR;
	tx[0] = 0;
	tx[1] = (tx_len - 4) >> 16;
	tx[2] = (tx_len - 4) >> 8;
	tx[3] = tx_len - 4;
	for (uint32_t pos = 0; pos < tx_len;) {
		int k = send(sock, tx + pos, tx_len - pos, 0);
		if (k <= 0)
			return LOCAL_ERROR;
		pos += k;
	}
	do {
		rx_len = 0;
		if (!receive(head, 4))
			return LOCAL_ERROR;
		uint32_t n = head[1] << 16 | head[2] << 8 | head[3];
		if (n < HEAD + 2 || n > sizeof(rx) || !receive(rx, n))
			return LOCAL_ERROR;
		rx_len = n;
		if (take(0, 4) != 0x424D53FE)
			return LOCAL_ERROR;
		status = take(8, 4);
	} while (status == WAITING); /* 对方说稍等，正式的应答在后面 */
	return status;
}

/* ---------------------------------------------------------------- 各条命令 */

#define NTLM_FLAGS 0x00088205 /* Unicode、NTLM、扩展会话安全 */

static uint32_t session_setup(const void *token, uint32_t n)
{
	begin(SESSION);
	put(25, 2);
	put(0x0100, 2); /* 支持签名，但不要求 */
	put(0, 8);
	put(HEAD + 24, 2);
	put(n, 2);
	put(0, 8);
	put_bytes(token, n);
	return exchange();
}

static uint32_t login(void)
{
	/* 匿名登录：第三步里用户名和密码都是空的 */
	static const uint8_t hello[32] = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 1, 0, 0, 0,
	                                  NTLM_FLAGS & 0xFF, NTLM_FLAGS >> 8 & 0xFF, NTLM_FLAGS >> 16};
	uint8_t              finish[65] = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 3, 0, 0, 0, 1, 0, 1, 0, 64};
	uint32_t             status;

	for (int i = 20; i < 60; i += 8) /* 五个空的字段，都指向末尾 */
		finish[i + 4] = 64;
	finish[60] = NTLM_FLAGS & 0xFF;
	finish[61] = (NTLM_FLAGS >> 8 & 0xFF) | 0x08; /* 匿名 */
	finish[62] = NTLM_FLAGS >> 16;

	begin(NEGOTIATE);
	put(36, 2);
	put(2, 2); /* 两种版本 */
	put(1, 2);
	put(0, 6);
	put(0x695A65706963, 8); /* 客户端编号，随意 */
	put(1, 8);
	put(0, 8);
	put(0x0202, 2);
	put(0x0210, 2);
	if ((status = exchange()))
		return status;
	status = session_setup(hello, sizeof(hello));
	if (status != MORE)
		return status ? status : (uint32_t)LOCAL_ERROR;
	session = take(40, 8);
	return session_setup(finish, sizeof(finish));
}

static uint32_t tree_connect(const char *ip, const char *share, uint32_t len)
{
	char     name[600];
	uint32_t at, n, status;

	if (strlen(ip) + len + 4 > sizeof(name))
		return LOCAL_ERROR;
	strcpy(name, "//");
	strcat(name, ip);
	strcat(name, "/");
	strncat(name, share, len);
	tree = 0;
	begin(TREE);
	put(9, 2);
	put(0, 2);
	put(HEAD + 8, 2);
	at = tx_len;
	put(0, 2);
	n = put_utf16(name);
	tx[at]     = n;
	tx[at + 1] = n >> 8;
	status     = exchange();
	tree       = take(36, 4);
	return status;
}

enum kind { DIR, PIPE, FILE_ };

static uint32_t open_file(const char *name, kind k)
{
	static const uint32_t access[] = {0x100081, 0x12019F, 0x120089}; /* 列目录；管道要读写；读文件 */
	static const uint8_t  options[] = {1, 0, 0x40}; /* 必须是目录；不限；不能是目录 */
	uint32_t at, n, status;

	begin(CREATE);
	put(57, 2);
	put(0, 2);
	put(2, 4);
	put(0, 8);
	put(0, 8);
	put(access[k], 4);
	put(0, 4);
	put(7, 4);
	put(1, 4); /* 只打开已有的 */
	put(options[k], 4);
	put(HEAD + 56, 2);
	at = tx_len;
	put(0, 2);
	put(0, 8);
	n = put_utf16(name);
	if (!n)
		put(0, 2); /* 根目录的名字是空的，但至少要有一个字节 */
	tx[at]     = n;
	tx[at + 1] = n >> 8;
	status     = exchange();
	if (!status && rx_len < HEAD + 80)
		return LOCAL_ERROR;
	if (!status)
		memcpy(file_id, rx + HEAD + 64, 16);
	return status;
}

static uint32_t list_dir(bool (*each)(const smb_entry &))
{
	static smb_entry e;
	uint32_t         status;

	for (;;) {
		begin(QUERY_DIR);
		put(33, 2);
		put(1, 1); /* FileDirectoryInformation */
		put(0, 5);
		put_bytes(file_id, 16);
		put(HEAD + 32, 2);
		put(2, 2);
		put(DATA_MAX, 4);
		put('*', 2);
		if ((status = exchange()))
			return status == NO_MORE ? (uint32_t)OK_ : status;
		uint32_t at = take(HEAD + 2, 2), end = at + take(HEAD + 4, 4);
		if (at < HEAD || end > rx_len || end - at < 64)
			return LOCAL_ERROR;
		for (uint32_t next = 1; next; at += next) {
			uint32_t attr = take(at + 56, 4);
			int64_t  time = take(at + 24, 8); /* 1601 年起，单位 100 纳秒 */

			next = take(at, 4);
			if (next && (next < 64 || next > end - at || end - at - next < 64))
				return LOCAL_ERROR;
			e.dir      = attr & 0x10;
			e.readonly = attr & 1;
			e.size     = e.dir ? 0 : take(at + 40, 8);
			e.mtime    = time > 116444736000000000 ? time / 10000000 - 11644473600 : 0;
			/* 与 SD 卡一样，不列隐藏的和 . 开头的；名字太长的也不列 */
			if (attr & 6 || !take_utf16(at + 64, take(at + 60, 4), e.name, sizeof(e.name)) || !*e.name || *e.name == '.')
				continue;
			if (!each(e))
				return OK_;
		}
	}
}

static uint32_t read_file(uint32_t limit, bool (*start)(uint32_t), bool (*data)(const uint8_t *, uint32_t))
{
	uint64_t size = take(HEAD + 48, 8); /* 打开文件的应答还在 rx 里 */
	uint32_t status, at, n;

	if (size > limit)
		size = limit;
	if (!start(size))
		return STOPPED;
	for (uint32_t pos = 0; pos < size; pos += n) {
		n = size - pos < DATA_MAX ? size - pos : DATA_MAX;
		begin(READ);
		put(49, 2);
		put(0, 2);
		put(n, 4);
		put(pos, 8);
		put_bytes(file_id, 16);
		put(1, 4);
		put(0, 13);
		if ((status = exchange()))
			return status;
		at = take(HEAD + 2, 1);
		uint32_t got = take(HEAD + 4, 4);
		if (at < HEAD || !got || got > n || at > rx_len || got > rx_len - at)
			return LOCAL_ERROR;
		n = got;
		if (!data(rx + at, n))
			return STOPPED;
	}
	return OK_;
}

/* 经管道发一个远程调用包，*at 是应答在 rx 里的位置 */
static uint32_t rpc(const void *data, uint32_t n, uint32_t *at, uint32_t *end)
{
	uint32_t status;

	begin(IOCTL);
	put(57, 2);
	put(0, 2);
	put(0x0011C017, 4); /* 写入并读回 */
	put_bytes(file_id, 16);
	put(HEAD + 56, 4);
	put(n, 4);
	put(0, 12);
	put(DATA_MAX, 4);
	put(1, 4);
	put(0, 4);
	put_bytes(data, n);
	status = exchange();
	*at    = take(HEAD + 32, 4);
	*end   = *at + take(HEAD + 36, 4);
	return status ? status : *at < HEAD || *at > rx_len || *end > rx_len || *end < *at + 24 ? (uint32_t)LOCAL_ERROR : (uint32_t)OK_;
}

/* 跳过或取出一个字符串：三个数（容量、偏移、字数），然后是内容，补齐到 4 字节 */
static bool rpc_string(uint32_t *at, char *out, uint32_t size)
{
	uint32_t n = take(*at + 8, 4);

	if (*at > rx_len || rx_len - *at < 12 || n > rx_len / 2)
		return false;
	if (out && !take_utf16(*at + 12, 2 * n, out, size))
		*out = 0;
	*at += 12 + (2 * n + 3) / 4 * 4;
	return true;
}

/* 列出共享名：srvsvc 管道的 NetrShareEnum */
static uint32_t list_shares(bool (*each)(const smb_entry &))
{
	static const uint8_t bind[72] = {
		5, 0, 11, 3, 0x10, 0, 0, 0, 72, 0, 0, 0, 1, 0, 0, 0, 0, 0x20, 0, 0x20, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0,
		0xC8, 0x4F, 0x32, 0x4B, 0x70, 0x16, 0xD3, 0x01, 0x12, 0x78, 0x5A, 0x47, 0xBF, 0x6E, 0xE1, 0x88, 3, 0, 0, 0,
		0x04, 0x5D, 0x88, 0x8A, 0xEB, 0x1C, 0xC9, 0x11, 0x9F, 0xE8, 0x08, 0x00, 0x2B, 0x10, 0x48, 0x60, 2, 0, 0, 0,
	};
	static const uint8_t request[56] = {
		5, 0, 0, 3, 0x10, 0, 0, 0, 56, 0, 0, 0, 2, 0, 0, 0, 32, 0, 0, 0, 0, 0, 15, 0,
		0, 0, 0, 0,             /* 服务器名：空 */
		1, 0, 0, 0, 1, 0, 0, 0, /* 第 1 级：名字、类型、说明 */
		1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0,
	};
	static smb_entry e;
	uint32_t         status, at, end, count, item;

	if ((status = rpc(bind, sizeof(bind), &at, &end)))
		return status;
	if (take(at + 2, 1) != 12 || (status = rpc(request, sizeof(request), &at, &end)))
		return status ? status : (uint32_t)LOCAL_ERROR;
	count = take(at + 36, 4);
	item  = at + 48;
	if (take(at + 2, 1) != 2 || count > rx_len / 12)
		return LOCAL_ERROR;
	at = item + 12 * count;
	for (; count--; item += 12) {
		if ((take(item, 4) && !rpc_string(&at, e.name, sizeof(e.name))) ||
		    (take(item + 8, 4) && !rpc_string(&at, nullptr, 0)))
			return LOCAL_ERROR;
		if (take(item + 4, 4) || !*e.name) /* 只要普通的磁盘共享 */
			continue;
		e.dir = true;
		if (!each(e))
			break;
	}
	return OK_;
}

/* 连接、登录，打开 path 指的目录或文件；空路径打开列共享名的管道 */
static uint32_t open_path(const char *ip, const char *path, kind k)
{
	const char *slash = strchr(path, '/');
	uint32_t    status;

	tree = session = message = 0;
	if ((status = login()))
		return status;
	if (!*path)
		return (status = tree_connect(ip, "IPC$", 4)) ? status : open_file("srvsvc", PIPE);
	status = tree_connect(ip, path, slash ? slash - path : strlen(path));
	return status ? status : open_file(slash ? slash + 1 : "", k);
}

/* 断开连接，对方会收拾会话和打开的文件 */
static const char *finish(uint32_t status)
{
	close(sock);
	switch (status) {
	case OK_: return nullptr;
	case STOPPED: return "stopped";
	case LOGON_FAILED:
	case DENIED: return "denied";
	case IS_DIR:
	case NO_FILE:
	case NO_PATH:
	case BAD_NETNAME: return "missing";
	default: return "protocol";
	}
}

const char *smb_list(const char *ip, const char *path, bool (*each)(const smb_entry &))
{
	uint32_t status;

	if (!open_socket(ip))
		return "connect";
	status = open_path(ip, path, DIR);
	return finish(status ? status : *path ? list_dir(each) : list_shares(each));
}

const char *smb_read(const char *ip, const char *path, uint32_t limit, bool (*start)(uint32_t),
                     bool (*data)(const uint8_t *, uint32_t))
{
	uint32_t status;

	if (!open_socket(ip))
		return "connect";
	status = *path ? open_path(ip, path, FILE_) : (uint32_t)NO_FILE;
	return finish(status ? status : read_file(limit, start, data));
}
