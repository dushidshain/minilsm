#include "minilsm/wal.h"

#include <filesystem>
#include <utility>

#include "minilsm/util.h"

namespace minilsm {

WALWriter::WALWriter(std::string path) : path_(std::move(path)) {}

WALWriter::~WALWriter() { Close(); }

Status WALWriter::Open(bool append) {
  Close();
  std::ios::openmode mode = std::ios::binary | std::ios::out;
  mode |= append ? std::ios::app : std::ios::trunc;
  out_.open(path_.c_str(), mode);
  if (!out_.is_open()) {
    return Status::IOError("failed to open WAL for write: " + path_);
  }
  open_ = true;
  return Status::OK();
}

Status WALWriter::Append(uint64_t seq, ValueType type, const std::string& key,
                         const std::string& value) {
  if (!open_) return Status::IOError("WAL is not open: " + path_);

  std::string payload;
  payload.reserve(1 + 8 + 4 + key.size() + 4 + value.size());
  PutFixed8(payload, static_cast<uint8_t>(type));
  PutFixed64(payload, seq);
  PutFixed32(payload, static_cast<uint32_t>(key.size()));
  payload.append(key);
  PutFixed32(payload, static_cast<uint32_t>(value.size()));
  payload.append(value);

  std::string record;
  record.reserve(8 + payload.size());
  PutFixed32(record, Crc32(payload));
  PutFixed32(record, static_cast<uint32_t>(payload.size()));
  record.append(payload);

  out_.write(record.data(), static_cast<std::streamsize>(record.size()));
  out_.flush();
  if (!out_.good()) {
    return Status::IOError("failed to append WAL record: " + path_);
  }
  return Status::OK();
}

void WALWriter::Close() {
  if (open_) {
    out_.flush();
    out_.close();
    open_ = false;
  }
}

Status RecoverWAL(const std::string& path, std::vector<WALRecord>* records,
                  bool* truncated) {
  if (truncated != nullptr) *truncated = false;
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return Status::OK();  // a missing WAL is an empty WAL
  }

  std::ifstream in(path.c_str(), std::ios::binary);
  if (!in.is_open()) {
    return Status::IOError("failed to open WAL for recovery: " + path);
  }
  in.seekg(0, std::ios::end);
  const std::streamoff file_size = in.tellg();
  if (file_size < 0) return Status::IOError("failed to stat WAL: " + path);
  in.seekg(0, std::ios::beg);

  std::string data(static_cast<size_t>(file_size), '\0');
  if (file_size > 0) {
    in.read(&data[0], file_size);
    if (!in) return Status::IOError("failed to read WAL: " + path);
  }

  size_t pos = 0;
  size_t valid_end = 0;
  bool cut = false;
  while (pos + 8 <= data.size()) {
    const size_t payload_start = pos + 8;
    size_t p = pos;
    uint32_t expected_crc = 0;
    uint32_t payload_len = 0;
    DecodeFixed32(data, p, &expected_crc);
    DecodeFixed32(data, p, &payload_len);

    if (payload_len > data.size() - payload_start) {
      cut = true;
      break;
    }
    const std::string payload = data.substr(payload_start, payload_len);
    if (Crc32(payload) != expected_crc) {
      cut = true;
      break;
    }

    size_t q = 0;
    uint8_t type_raw = 0;
    uint64_t seq = 0;
    uint32_t key_len = 0;
    uint32_t value_len = 0;
    if (!DecodeFixed8(payload, q, &type_raw) || type_raw > 1 ||
        !DecodeFixed64(payload, q, &seq) ||
        !DecodeFixed32(payload, q, &key_len) || key_len > payload.size() - q) {
      cut = true;
      break;
    }
    std::string key = payload.substr(q, key_len);
    q += key_len;
    if (!DecodeFixed32(payload, q, &value_len) ||
        value_len != payload.size() - q) {
      cut = true;
      break;
    }
    std::string value = payload.substr(q, value_len);

    WALRecord record;
    record.seq = seq;
    record.type = type_raw == 0 ? ValueType::kDeletion : ValueType::kValue;
    record.key = std::move(key);
    record.value = std::move(value);
    records->push_back(std::move(record));
    pos = payload_start + payload_len;
    valid_end = pos;
  }

  if (pos < data.size() && data.size() - pos < 8) {
    // Fewer than 8 trailing bytes: a torn record header.
    cut = true;
  }
  if (cut && valid_end < data.size()) {
    // Drop the torn tail before any new append so later records stay
    // reachable by future recovery scans.
    std::error_code ec;
    std::filesystem::resize_file(path, valid_end, ec);
    if (ec) {
      return Status::IOError("failed to truncate torn WAL tail: " + ec.message());
    }
  }
  if (truncated != nullptr) *truncated = cut;
  return Status::OK();
}

}  // namespace minilsm