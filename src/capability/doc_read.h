/* doc_read：把工作区内的文档抽成可读文本，供 read_document 使用。 */
#ifndef NEO_DOC_READ_H
#define NEO_DOC_READ_H

#include <stddef.h>

/*
 * 读取 path 指向的文件，按扩展名和文件头选择抽取方式。
 * 成功返回 0，*out 为堆字符串，调用方 free。失败返回 -1，*out 仍可能带 ERROR 文本。
 * max_bytes 限制读入和输出规模；<=0 时用 262144。
 */
int neo_doc_read(const char *path, int max_bytes, char **out, size_t *out_len);

#endif
