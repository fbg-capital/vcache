// SPDX-FileCopyrightText: 2026 Unto Labs
// SPDX-License-Identifier: Apache-2.0
#include "storage/chain.h"

#include <zstd.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>

#include "hash/hasher.h"
#include "util/log.h"
#include "util/str.h"

namespace vcache::storage {
namespace {

// Bumped when the section layout changes. A mismatch reads as a miss, which is
// what should happen to an entry this build cannot interpret. '02' added the
// per-file flags byte that carries the execute bit.
constexpr char kMagic[8] = {'V', 'C', 'A', 'C', 'H', 'E', '0', '2'};
// The '02' body in one zstd frame. Both are written and both are read: a body
// compression does not shrink stays '02', and so do entries stored before it.
constexpr char kCompressedMagic[8] = {'V', 'C', 'A', 'C', 'H', 'E', '0', '3'};
constexpr size_t kMagicLen = sizeof(kMagic);
constexpr size_t kHeaderLen = kMagicLen + hash::kDigestHexLen + 8;

// ccache's default. A -O0 -g object shrinks about sixfold at this level, and
// higher levels cost compile-side CPU for a few percent more.
constexpr int kEntryZstdLevel = 1;

void AppendU64(std::string* out, uint64_t value) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>(value >> (8 * i)));
}

bool ReadU64(std::string_view data, size_t* pos, uint64_t* out) {
  if (*pos + 8 > data.size()) return false;
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<uint64_t>(static_cast<unsigned char>(data[*pos + i])) << (8 * i);
  }
  *pos += 8;
  *out = value;
  return true;
}

// Per-file flags in a kFile section. Only the execute bit is carried: the rest
// of the mode is the caller's business, and rustc emits nothing else unusual.
constexpr char kFileFlagExecutable = 0x01;

void AppendSection(std::string* out, SectionKind kind, const std::string& payload) {
  out->push_back(static_cast<char>(kind));
  AppendU64(out, payload.size());
  out->append(payload);
}

// A checksum over what is stored catches truncated uploads, bit rot and an
// entry a crash left torn; a corrupt object silently linked into a binary
// would be far worse than a miss. The length makes a short file fail before
// any hashing.
std::string EncodeEntry(const char (&magic)[kMagicLen], std::string_view payload) {
  std::string out;
  out.reserve(kHeaderLen + payload.size());
  out.append(magic, kMagicLen);
  out.append(hash::HashString(payload));
  AppendU64(&out, payload.size());
  out.append(payload);
  return out;
}

struct StoredPayload {
  std::string_view bytes;
  bool compressed = false;
};

std::optional<StoredPayload> IntactPayload(std::string_view data, bool hash_payload = true) {
  if (data.size() < kHeaderLen) return std::nullopt;
  StoredPayload stored;
  if (data.compare(0, kMagicLen, std::string_view(kCompressedMagic, kMagicLen)) == 0) {
    stored.compressed = true;
  } else if (data.compare(0, kMagicLen, std::string_view(kMagic, kMagicLen)) != 0) {
    return std::nullopt;
  }
  size_t pos = kMagicLen;
  const std::string_view digest = data.substr(pos, hash::kDigestHexLen);
  pos += hash::kDigestHexLen;
  uint64_t payload_len = 0;
  if (!ReadU64(data, &pos, &payload_len)) return std::nullopt;
  if (pos + payload_len != data.size()) return std::nullopt;
  stored.bytes = data.substr(pos, static_cast<size_t>(payload_len));
  if (hash_payload && hash::HashString(stored.bytes) != digest) {
    VCACHE_LOG("cache entry failed checksum verification");
    return std::nullopt;
  }
  return stored;
}

constexpr size_t kSectionHeaderLen = 1 + 8;

using DecompressContext = std::unique_ptr<ZSTD_DCtx, size_t (*)(ZSTD_DCtx*)>;

// Fills `out` with the next `len` bytes the frame decodes to. `last` is what
// the final call returned: 0 once the frame has ended.
bool DecompressNext(ZSTD_DCtx* context, ZSTD_inBuffer* in, char* out, size_t len,
                    size_t* last) {
  ZSTD_outBuffer buffer{out, len, 0};
  while (buffer.pos < buffer.size) {
    const size_t in_before = in->pos;
    const size_t out_before = buffer.pos;
    *last = ZSTD_decompressStream(context, &buffer, in);
    if (ZSTD_isError(*last)) return false;
    if (in->pos == in_before && buffer.pos == out_before) return false;
  }
  return true;
}

bool ParseBody(std::string_view body, Blob* blob);

// The frame must be exactly one frame that records its decompressed size, so
// a short decompression is an error rather than a smaller object. SerializeBlob
// writes the object first, and it is most of a compile's entry: it is decoded
// straight into blob->object rather than into a body buffer and copied out,
// which for a 100 MB debug object saves a copy and the page faults of a second
// buffer that size.
bool DecompressAndParse(std::string_view frame, Blob* blob) {
  const unsigned long long frame_body_len = ZSTD_getFrameContentSize(frame.data(), frame.size());
  if (frame_body_len == ZSTD_CONTENTSIZE_UNKNOWN || frame_body_len == ZSTD_CONTENTSIZE_ERROR ||
      frame_body_len > SIZE_MAX) {
    return false;
  }
  if (ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frame.size()) return false;
  const auto body_len = static_cast<size_t>(frame_body_len);
  const DecompressContext context(ZSTD_createDCtx(), ZSTD_freeDCtx);
  if (!context) return false;
  ZSTD_inBuffer in{frame.data(), frame.size(), 0};
  size_t last = 1;
  std::string rest;
  size_t rest_filled = 0;
  bool decoded = true;
  if (body_len >= kSectionHeaderLen) {
    char header[kSectionHeaderLen];
    decoded = DecompressNext(context.get(), &in, header, kSectionHeaderLen, &last);
    uint64_t object_len = 0;
    size_t pos = 1;
    const bool object_first =
        decoded && static_cast<SectionKind>(static_cast<unsigned char>(header[0])) ==
                       SectionKind::kObject &&
        ReadU64(std::string_view(header, kSectionHeaderLen), &pos, &object_len) &&
        object_len <= body_len - kSectionHeaderLen;
    if (object_first) {
      blob->object.resize(static_cast<size_t>(object_len));
      decoded = DecompressNext(context.get(), &in, blob->object.data(), blob->object.size(),
                               &last);
      rest.resize(body_len - kSectionHeaderLen - blob->object.size());
    } else if (decoded) {
      rest.resize(body_len);
      std::memcpy(rest.data(), header, kSectionHeaderLen);
      rest_filled = kSectionHeaderLen;
    }
  } else {
    rest.resize(body_len);
  }
  decoded = decoded && DecompressNext(context.get(), &in, rest.data() + rest_filled,
                                      rest.size() - rest_filled, &last);
  if (decoded && last != 0) {
    // Every byte the frame declares has been decoded; it must end here.
    char extra;
    ZSTD_outBuffer tail{&extra, 1, 0};
    last = ZSTD_decompressStream(context.get(), &tail, &in);
    decoded = !ZSTD_isError(last) && tail.pos == 0;
  }
  if (!decoded || last != 0 || in.pos != in.size) {
    VCACHE_LOG("cache entry failed to decompress");
    return false;
  }
  return ParseBody(rest, blob);
}

}  // namespace

bool BlobIntact(std::string_view data) { return IntactPayload(data).has_value(); }

std::string SerializeBlob(const Blob& blob) {
  std::string body;
  AppendSection(&body, SectionKind::kObject, blob.object);
  if (blob.has_depfile) AppendSection(&body, SectionKind::kDepFile, blob.depfile);
  if (!blob.stderr_text.empty()) {
    AppendSection(&body, SectionKind::kStderr, blob.stderr_text);
  }
  if (!blob.meta.empty()) AppendSection(&body, SectionKind::kMeta, blob.meta);
  if (blob.has_dep_manifest) {
    AppendSection(&body, SectionKind::kDepManifest, blob.dep_manifest);
  }
  for (const BlobFile& file : blob.files) {
    // Length-prefixed name so a name containing any byte stays unambiguous,
    // then a flags byte, then the contents.
    std::string payload;
    AppendU64(&payload, file.name.size());
    payload.append(file.name);
    payload.push_back(file.executable ? kFileFlagExecutable : 0);
    payload.append(file.contents);
    AppendSection(&body, SectionKind::kFile, payload);
  }
  for (const BlobSidecarFile& file : blob.sidecar_files) {
    std::string payload;
    AppendU64(&payload, file.name.size());
    payload.append(file.name);
    payload.push_back(file.executable ? kFileFlagExecutable : 0);
    payload.append(file.digest);
    AppendSection(&body, SectionKind::kSidecarFile, payload);
  }

  const size_t bound = ZSTD_compressBound(body.size());
  const std::unique_ptr<char[]> frame(new char[bound]);
  const size_t frame_len =
      ZSTD_compress(frame.get(), bound, body.data(), body.size(), kEntryZstdLevel);
  if (!ZSTD_isError(frame_len) && frame_len < body.size()) {
    return EncodeEntry(kCompressedMagic, std::string_view(frame.get(), frame_len));
  }
  return EncodeEntry(kMagic, body);
}

namespace {

bool DeserializePayload(const std::string& data, bool hash_payload, Blob* blob) {
  const std::optional<StoredPayload> stored = IntactPayload(data, hash_payload);
  if (!stored) return false;
  // An uncompressed body stays in `data`. Sections are views into it; each
  // field is filled once from its view, so the body is not copied aside.
  if (!stored->compressed) return ParseBody(stored->bytes, blob);
  return DecompressAndParse(stored->bytes, blob);
}

}  // namespace

bool DeserializeBlob(const std::string& data, Blob* blob) {
  return DeserializePayload(data, /*hash_payload=*/true, blob);
}

bool DeserializeIntactBlob(const std::string& data, Blob* blob) {
  return DeserializePayload(data, /*hash_payload=*/false, blob);
}

bool DeserializeHit(const GetResult& got, Blob* blob) {
  return got.intact ? DeserializeIntactBlob(got.value, blob) : DeserializeBlob(got.value, blob);
}

namespace {

bool ParseBody(std::string_view body, Blob* blob) {
  size_t bpos = 0;
  while (bpos < body.size()) {
    if (bpos + 1 > body.size()) return false;
    const auto kind = static_cast<SectionKind>(static_cast<unsigned char>(body[bpos]));
    bpos += 1;
    uint64_t len = 0;
    if (!ReadU64(body, &bpos, &len)) return false;
    if (bpos + len > body.size()) return false;
    const std::string_view payload = body.substr(bpos, static_cast<size_t>(len));
    bpos += static_cast<size_t>(len);

    switch (kind) {
      case SectionKind::kObject:
        blob->object.assign(payload.data(), payload.size());
        break;
      case SectionKind::kDepFile:
        blob->depfile.assign(payload.data(), payload.size());
        blob->has_depfile = true;
        break;
      case SectionKind::kStderr:
        blob->stderr_text.assign(payload.data(), payload.size());
        break;
      case SectionKind::kMeta:
        blob->meta.assign(payload.data(), payload.size());
        break;
      case SectionKind::kDepManifest:
        blob->dep_manifest.assign(payload.data(), payload.size());
        blob->has_dep_manifest = true;
        break;
      case SectionKind::kFile: {
        size_t fpos = 0;
        uint64_t name_len = 0;
        if (!ReadU64(payload, &fpos, &name_len)) return false;
        if (fpos + name_len + 1 > payload.size()) return false;
        BlobFile file;
        file.name.assign(payload.data() + fpos, static_cast<size_t>(name_len));
        const auto flags = static_cast<unsigned char>(payload[fpos + name_len]);
        file.executable = (flags & kFileFlagExecutable) != 0;
        const size_t contents_at = fpos + static_cast<size_t>(name_len) + 1;
        file.contents.assign(payload.data() + contents_at, payload.size() - contents_at);
        blob->files.push_back(std::move(file));
        break;
      }
      case SectionKind::kSidecarFile: {
        size_t fpos = 0;
        uint64_t name_len = 0;
        if (!ReadU64(payload, &fpos, &name_len)) return false;
        if (fpos + name_len + 1 + hash::kDigestHexLen != payload.size()) return false;
        BlobSidecarFile file;
        file.name.assign(payload.data() + fpos, static_cast<size_t>(name_len));
        const auto flags = static_cast<unsigned char>(payload[fpos + name_len]);
        file.executable = (flags & kFileFlagExecutable) != 0;
        file.digest.assign(payload.substr(fpos + static_cast<size_t>(name_len) + 1));
        if (!std::all_of(file.digest.begin(), file.digest.end(), [](unsigned char c) {
              return std::isdigit(c) != 0 || (c >= 'a' && c <= 'f');
            })) {
          return false;
        }
        blob->sidecar_files.push_back(std::move(file));
        break;
      }
      default:
        // Unknown section from a newer vcache: skip it rather than fail.
        break;
    }
  }
  return true;
}

}  // namespace

void CacheChain::AddLayer(std::unique_ptr<Storage> layer) {
  if (layer != nullptr) layers_.push_back(std::move(layer));
}

void CacheChain::SetRemote(std::unique_ptr<RemoteCache> remote,
                           std::function<void(CacheChain*)> build_local) {
  remote_ = std::move(remote);
  build_local_ = std::move(build_local);
}

void CacheChain::FallBackToLocal() {
  VCACHE_LOG(remote_->Name() + " stopped answering; using local cache layers");
  remote_.reset();
  if (build_local_) {
    auto build = std::move(build_local_);
    build_local_ = nullptr;
    build(this);
  }
}

GetResult CacheChain::Get(const std::string& key) {
  GetResult result;
  if (remote_ != nullptr) {
    if (remote_->Get(key, &result)) return result;
    result = GetResult();
    FallBackToLocal();
  }
  for (size_t i = 0; i < layers_.size(); ++i) {
    std::string value;
    if (!layers_[i]->Get(key, &value)) {
      // A layer that is broken rather than merely cold still lets the lookup
      // fall through to the next one; the build must not stop for it here.
      if (layers_[i]->failed()) {
        result.errors.push_back(layers_[i]->Name() + ": " + layers_[i]->last_error());
      }
      continue;
    }

    result.hit = true;
    result.value = std::move(value);
    result.layer = layers_[i]->Name();
    result.intact = layers_[i]->checks_entries();

    // Backfill the faster layers this lookup passed through.
    for (size_t j = 0; j < i; ++j) {
      if (!layers_[j]->writable()) continue;
      if (layers_[j]->Put(key, result.value)) {
        VCACHE_LOG("backfilled " + layers_[j]->Name() + " from " + result.layer);
      } else if (layers_[j]->failed()) {
        result.errors.push_back(layers_[j]->Name() + ": " + layers_[j]->last_error());
      }
    }
    return result;
  }
  return result;
}

GetResult CacheChain::GetLocal(const std::string& key) {
  if (remote_ != nullptr) return Get(key);
  GetResult result;
  for (auto& layer : layers_) {
    if (layer->remote()) continue;
    std::string value;
    if (!layer->Get(key, &value)) {
      if (layer->failed()) result.errors.push_back(layer->Name() + ": " + layer->last_error());
      continue;
    }
    result.hit = true;
    result.value = std::move(value);
    result.layer = layer->Name();
    result.intact = layer->checks_entries();
    return result;
  }
  return result;
}

GetResult CacheChain::GetAfter(const std::string& key, const std::string& after) {
  GetResult result;
  if (remote_ != nullptr) {
    if (remote_->GetAfter(key, after, &result)) return result;
    result = GetResult();
    FallBackToLocal();
  }
  bool past = false;
  for (auto& layer : layers_) {
    if (!past) {
      past = layer->Name() == after;
      continue;
    }
    std::string value;
    if (!layer->Get(key, &value)) {
      if (layer->failed()) result.errors.push_back(layer->Name() + ": " + layer->last_error());
      continue;
    }
    result.hit = true;
    result.value = std::move(value);
    result.layer = layer->Name();
    result.intact = layer->checks_entries();
    return result;
  }
  return result;
}

PutResult CacheChain::PutBefore(const std::string& key, const std::string& value,
                                const std::string& layer) {
  PutResult result;
  if (remote_ != nullptr) return result;
  // A name no layer has (a daemon's "memory" after falling back, say) would
  // otherwise make every layer "faster", S3 included.
  const bool known = std::any_of(layers_.begin(), layers_.end(),
                                 [&](const auto& l) { return l->Name() == layer; });
  if (!known) return result;
  for (auto& faster : layers_) {
    if (faster->Name() == layer) break;
    if (!faster->writable()) continue;
    if (faster->Put(key, value)) {
      result.stored = true;
    } else if (faster->failed()) {
      result.errors.push_back(faster->Name() + ": " + faster->last_error());
    }
  }
  return result;
}

PutResult CacheChain::Put(const std::string& key, const std::string& value) {
  PutResult result;
  if (remote_ != nullptr) {
    if (remote_->Put(key, value, &result)) return result;
    result = PutResult();
    FallBackToLocal();
  }
  for (auto& layer : layers_) {
    if (!layer->writable()) continue;
    if (layer->Put(key, value)) {
      result.stored = true;
    } else {
      VCACHE_LOG("store failed on layer " + layer->Name());
      if (layer->failed()) {
        result.errors.push_back(layer->Name() + ": " + layer->last_error());
      }
    }
  }
  return result;
}

std::vector<std::string> CacheChain::LayerNames() const {
  std::vector<std::string> names;
  if (remote_ != nullptr) names.push_back(remote_->Name());
  names.reserve(layers_.size());
  for (const auto& layer : layers_) names.push_back(layer->Name());
  return names;
}

void CacheChain::Trim() {
  for (auto& layer : layers_) layer->Trim();
}

}  // namespace vcache::storage
