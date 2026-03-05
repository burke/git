#include "test-tool.h"
#include "index-v5.h"

static void *map_file(const char *path, size_t *size)
{
	struct stat st;
	int fd;
	void *map;

	if (stat(path, &st))
		die_errno("cannot stat %s", path);
	if (st.st_size < 0)
		die("negative file size for %s", path);
	*size = st.st_size;
	fd = xopen(path, O_RDONLY);
	map = xmmap(NULL, *size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	return map;
}

static int cmd_dump_base(const char *path)
{
	size_t size;
	void *map = map_file(path, &size);
	const struct v5_base_header *hdr = map;

	if (size < sizeof(*hdr))
		die("file too small: %s", path);

	printf("entries %u\n", hdr->entry_count);
	printf("generation %llu\n", (unsigned long long)hdr->generation);
	printf("hash_table_slots %u\n", hdr->hash_table_slots);
	munmap(map, size);
	return 0;
}

static int cmd_dump_delta(const char *path)
{
	size_t size;
	void *map = map_file(path, &size);
	const struct v5_delta_header *hdr = map;

	if (size < sizeof(*hdr))
		die("file too small: %s", path);

	printf("base_generation %llu\n", (unsigned long long)hdr->base_generation);
	printf("replacements %u\n", hdr->num_replacements);
	printf("additions %u\n", hdr->num_additions);
	printf("delete_bitmap_size %u\n", hdr->delete_bitmap_size);
	munmap(map, size);
	return 0;
}

int cmd__index_v5(int argc, const char **argv)
{
	if (argc != 3)
		die("usage: test-tool index-v5 <base|delta> <path>");
	if (!strcmp(argv[1], "base"))
		return cmd_dump_base(argv[2]);
	if (!strcmp(argv[1], "delta"))
		return cmd_dump_delta(argv[2]);
	die("unknown subcommand: %s", argv[1]);
}
