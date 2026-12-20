/*
 * This file is part of the PulseView project.
 * PXView is based on PulseView.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2016 DreamSourceLab <support@dreamsourcelab.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

#include <libsigrokdecode.h>

#include <cstring>
#include <stdexcept>

#include "pv/data/decode/annotation.h"
#include "pv/data/decode/decoderstatus.h"
 

namespace pv {
namespace data {
namespace decode {
 
Annotation::Annotation(const srd_proto_data *const pdata, DecoderStatus *status)
{
	if (!pdata) {
		throw std::invalid_argument("Annotation: pdata is nullptr");
	}
	const srd_proto_data_annotation *const pda =
		static_cast<const srd_proto_data_annotation *>(pdata->data);
	if (!pda) {
		throw std::invalid_argument("Annotation: pda is nullptr");
	}
	_start_sample =	pdata->start_sample;
	_end_sample	  =	pdata->end_sample;
	_format 	= static_cast<short>(pda->ann_class);
    _type 		= static_cast<short>(pda->ann_type);
	set_text(pda->ann_text, pda->str_number_hex, status);
}

Annotation::Annotation(const srd_ann_item &item, DecoderStatus *status)
	: _start_sample(item.start_sample), _end_sample(item.end_sample),
	  _format(static_cast<short>(item.ann_class)), _type(static_cast<short>(item.ann_type))
{
	set_text(item.ann_text, item.str_number_hex, status);
}

void Annotation::set_text(const char *const *lines, const char *hex, DecoderStatus *status)
{
	if (!status)
		throw std::invalid_argument("Annotation: status is nullptr");

	const bool is_numeric = *hex && std::strlen(hex) <= DECODER_MAX_DATA_BLOCK_LEN;
	_text = status->m_resTable.intern(lines, hex, is_numeric);

	// 数值标记只增不减，语义与旧的 "|= is_numeric" 等价：条目存在即代表
	// 本解码轮次已经出现过数值，而 clear() 会同时清表与标记。
	if (is_numeric)
		status->m_bNumeric.store(true, std::memory_order_relaxed);
}

Annotation::Annotation()
{
    _start_sample = 0;
    _end_sample = 0;
	_format = 0;
	_type = 0;
}
 
Annotation::~Annotation()
{
}
  
const std::vector<QString>& Annotation::annotations(int fmt) const
{
	// 默认构造（无文本）的注解返回空表。旧实现此时会解引用未初始化的
	// _status 指针 —— 这也是把所有权切开后顺带修掉的一处 UB。
	static const std::vector<QString> empty_vec;
	if (!_text)
		return empty_vec;

	// 文本不可变，格式派生与缓存全部在 AnnotationText 内部完成；
	// 这里不再读写任何共享可变状态。
	return _text->lines(fmt);
}

bool Annotation::is_numberic() const
{
	return _text && _text->is_numeric();
}

} // namespace decode
} // namespace data
} // namespace pv
