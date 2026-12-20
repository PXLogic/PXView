#include <libsigrokdecode.h>
#include "pv/data/decode/decoder.h"
#include <cassert>
#include "pv/base/log.h"

namespace pv {
namespace data {
namespace decode {

Decoder::Decoder(const srd_decoder *const dec):
    _decoder(dec)
{
	_shown = true;
	_decode_start = 0;
	_decode_end = 0;
}

Decoder::~Decoder()
{
    for (auto i = _options.begin(); i != _options.end(); i++){
        if ((*i).second)
            g_variant_unref((*i).second);
	}
}
  
void Decoder::set_probes(std::map<const srd_channel *, int> probes) {
  pxv_info("Decoder::set_probes called with map size: %d", static_cast<int>(probes.size()));
  for(auto it = probes.begin(); it != probes.end(); it++) {
     pxv_info("Decoder::set_probes probe '%s' -> %d", (*it).first->id, (*it).second);
  }
  _probes = probes;
  // 重新绑定的通道不再属于“用户显式置空”。
  for (auto &entry : _probes)
    _unbound_probes.erase(entry.first);
}

bool Decoder::is_probe_explicitly_unbound(const srd_channel *const pdch) const {
  assert(pdch);
  return _unbound_probes.find(pdch) != _unbound_probes.end();
}

void Decoder::set_probe_explicitly_unbound(const srd_channel *const pdch,
                                           bool unbound) {
  assert(pdch);
  if (unbound)
    _unbound_probes.insert(pdch);
  else
    _unbound_probes.erase(pdch);
}
  
void Decoder::set_option(const char *id, GVariant *value)
{
	if (!value) {
		pxv_warn("%s", "Decoder::set_option: value is nullptr");
		return;
	}
	assert(value);
    if (_options[id]) {
        g_variant_unref(_options[id]);
    }
	g_variant_ref_sink(value);
    _options[id] = value;
}

void Decoder::set_decode_region(uint64_t start, uint64_t end)
{
    _decode_start = start;
    _decode_end = end;
}
  
bool Decoder::commit()
{
    return true;
}

int Decoder::first_probe_index()
{
	auto it = _probes.begin();
	if (it != _probes.end()){
		return (*it).second;
	}

	return -1;
}

bool Decoder::is_binded_probe(const srd_channel *const pdch)
{
	assert(pdch);

	auto it = _probes.find(pdch);
	return it != _probes.end();
}

int Decoder::binded_probe_index(const srd_channel *const pdch)
{
	assert(pdch);

	auto it = _probes.find(pdch);
	if (it != _probes.end()){
		return (*it).second;
	}

	return -1;
}

std::vector<const srd_channel*> Decoder::binded_probe_list()
{
	std::vector<const srd_channel*> lst;

	for (auto it = _probes.begin(); it != _probes.end(); ++it){ 
		lst.push_back((*it).first);
	}

	return lst;
}

bool Decoder::have_required_probes()
{
	pxv_info("decoder:%p", this);

	for (GSList *l = _decoder->channels; l; l = l->next) {
		const srd_channel *const pdch = static_cast<const srd_channel*>(l->data);
		pxv_info("base decoder:%p", static_cast<const void*>(pdch));
	}

	for (auto it = _probes.begin(); it != _probes.end(); ++it){
		const srd_channel *const pdch = (*it).first;
		pxv_info("got decoder:%p", static_cast<const void*>(pdch));
	}

	for (GSList *l = _decoder->channels; l; l = l->next) {
		const srd_channel *const pdch = static_cast<const srd_channel*>(l->data);
		assert(pdch);
		if (_probes.find(pdch) == _probes.end())
			return false;
	}

	return true;
}

srd_decoder_inst* Decoder::create_decoder_inst(srd_session *session)
{
	GHashTable *const opt_hash = g_hash_table_new_full(g_str_hash,
		g_str_equal, g_free, (GDestroyNotify)g_variant_unref);

	for (auto i = _options.begin(); i != _options.end(); i++)
	{
		GVariant *const value = (*i).second;
		g_variant_ref(value);
		g_hash_table_replace(opt_hash, reinterpret_cast<void*>(g_strdup(
			(*i).first.c_str())), value);
	}

	srd_decoder_inst *const decoder_inst = srd_inst_new(
		session, _decoder->id, opt_hash);
	g_hash_table_destroy(opt_hash);

	if(!decoder_inst)
		return nullptr;

	GHashTable *const probes = g_hash_table_new_full(g_str_hash,
		g_str_equal, g_free, (GDestroyNotify)g_variant_unref);

    for(auto it = _probes.begin(); it != _probes.end(); it++)
	{
        GVariant *const gvar = g_variant_new_int32((*it).second);
		g_variant_ref_sink(gvar);
		/* g_strdup the channel id — the hash table owns the key copy
		 * and will g_free it on destroy. Without this, g_hash_table_destroy
		 * would free srd_channel::id which is owned by srd_decoder. */
		g_hash_table_insert(probes, g_strdup((*it).first->id), gvar);
	}

    srd_inst_channel_set_all(decoder_inst, probes);
	g_hash_table_destroy(probes);

	return decoder_inst;
}

} // decode
} // data
} // pv
