/*
 * This file is part of the PulseView project.
 * PXView is based on PulseView.
 * 
 * Copyright (C) 2013 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2014 DreamSourceLab <support@dreamsourcelab.com>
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

#ifndef PXVIEW_PV_DATA_DECODE_DECODER_H
#define PXVIEW_PV_DATA_DECODE_DECODER_H

#include <map>
#include <set>
#include <string>
#include <sstream>
#include <iostream>
#include <vector>  
#include <glib.h>
#include <libsigrokdecode/libsigrokdecode.h>

struct srd_decoder;
struct srd_decoder_inst;
struct srd_channel;
struct srd_session;

namespace pv {
namespace data {
namespace decode {

class Decoder
{
public:
	Decoder(const srd_decoder *const decoder);

public: 

	virtual ~Decoder();

	inline const srd_decoder* decoder(){
        return _decoder;
    }

	inline bool shown(){
        return _shown;
    }

	inline void show(bool show = true){
        _shown = show;
    }

    inline bool have_probes(){
        return _probes.size() > 0;
    }

    int first_probe_index();

    bool is_binded_probe(const srd_channel *const pdch);

    int binded_probe_index(const srd_channel *const pdch);

    std::vector<const srd_channel*> binded_probe_list();

    void set_probes(std::map<const srd_channel*, int> probes);

    // 用户显式将通道设为 "-"（不绑定）时记录在案：重新打开选项对话框时
    // 不应再对该通道执行自动字符匹配。与“从未配置”的通道区分开。
    bool is_probe_explicitly_unbound(const srd_channel *const pdch) const;

    void set_probe_explicitly_unbound(const srd_channel *const pdch, bool unbound);

	inline std::map<std::string, GVariant*>& options(){
        return _options;
    }

	void set_option(const char *id, GVariant *value);

	bool have_required_probes();

    srd_decoder_inst* create_decoder_inst(srd_session *session);

    void set_decode_region(uint64_t start, uint64_t end);

    inline uint64_t decode_start(){
        return _decode_start;
    }

    inline void reset_start(){
        _decode_start = 0;
    }

    inline uint64_t decode_end(){
        return _decode_end;
    }

    bool commit();

    inline int get_channel_type(const srd_channel* ch){
        return ch->type;
    }

    inline const srd_decoder* get_dec_handel(){
        return _decoder;
    }

private:
	const srd_decoder *const _decoder;
 
    std::map<const srd_channel*, int>   _probes;
    // 用户显式置为 "-" 的通道（见 is_probe_explicitly_unbound）。
    std::set<const srd_channel*>        _unbound_probes;
	std::map<std::string, GVariant*>    _options;
    uint64_t        _decode_start;
    uint64_t        _decode_end;

    bool            _shown;
};

} // namespace decode
} // namespace data
} // namespace pv

#endif // PXVIEW_PV_DATA_DECODE_DECODER_H
