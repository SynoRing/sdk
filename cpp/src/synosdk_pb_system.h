/* SPDX-License-Identifier: Apache-2.0
 *
 * Included by the vendored pb.h through PB_SYSTEM_HEADER.
 *
 * synosdk carries its own private copy of the nanopb runtime inside the
 * library. Applications that link synosdk may link another nanopb, possibly a
 * different version. To keep the two apart, every external nanopb symbol is
 * renamed here with a synosdk_ prefix. The vendored sources stay unmodified.
 */
#ifndef SYNOSDK_PB_SYSTEM_H
#define SYNOSDK_PB_SYSTEM_H

/* What pb.h would have included itself. */
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* pb_common.c */
#define pb_field_iter_begin synosdk_pb_field_iter_begin
#define pb_field_iter_begin_extension synosdk_pb_field_iter_begin_extension
#define pb_field_iter_next synosdk_pb_field_iter_next
#define pb_field_iter_find synosdk_pb_field_iter_find
#define pb_field_iter_find_extension synosdk_pb_field_iter_find_extension
#define pb_field_iter_begin_const synosdk_pb_field_iter_begin_const
#define pb_field_iter_begin_extension_const synosdk_pb_field_iter_begin_extension_const
#define pb_default_field_callback synosdk_pb_default_field_callback
#define pb_validate_utf8 synosdk_pb_validate_utf8

/* pb_decode.c */
#define pb_read synosdk_pb_read
#define pb_istream_from_buffer synosdk_pb_istream_from_buffer
#define pb_decode_varint32 synosdk_pb_decode_varint32
#define pb_decode_varint synosdk_pb_decode_varint
#define pb_skip_varint synosdk_pb_skip_varint
#define pb_skip_string synosdk_pb_skip_string
#define pb_decode_tag synosdk_pb_decode_tag
#define pb_skip_field synosdk_pb_skip_field
#define pb_make_string_substream synosdk_pb_make_string_substream
#define pb_close_string_substream synosdk_pb_close_string_substream
#define pb_decode_ex synosdk_pb_decode_ex
#define pb_decode synosdk_pb_decode
#define pb_release synosdk_pb_release
#define pb_decode_bool synosdk_pb_decode_bool
#define pb_decode_svarint synosdk_pb_decode_svarint
#define pb_decode_fixed32 synosdk_pb_decode_fixed32
#define pb_decode_fixed64 synosdk_pb_decode_fixed64
#define pb_decode_double_as_float synosdk_pb_decode_double_as_float

/* pb_encode.c */
#define pb_ostream_from_buffer synosdk_pb_ostream_from_buffer
#define pb_write synosdk_pb_write
#define pb_encode synosdk_pb_encode
#define pb_encode_ex synosdk_pb_encode_ex
#define pb_get_encoded_size synosdk_pb_get_encoded_size
#define pb_encode_varint synosdk_pb_encode_varint
#define pb_encode_svarint synosdk_pb_encode_svarint
#define pb_encode_fixed32 synosdk_pb_encode_fixed32
#define pb_encode_fixed64 synosdk_pb_encode_fixed64
#define pb_encode_tag synosdk_pb_encode_tag
#define pb_encode_tag_for_field synosdk_pb_encode_tag_for_field
#define pb_encode_string synosdk_pb_encode_string
#define pb_encode_submessage synosdk_pb_encode_submessage
#define pb_encode_float_as_double synosdk_pb_encode_float_as_double

#endif /* SYNOSDK_PB_SYSTEM_H */
