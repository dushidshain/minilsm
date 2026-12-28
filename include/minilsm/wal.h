#pragma once

#include <fstream>
#include <string>
#include <vector>

#include "minilsm/status.h"
#include "minilsm/types.h"

namespace minilsm {

struct WALRecord {
  uint64_t seq = 0;
  ValueType type = ValueType::kValue;
  std::string key;
  std::string value;
};

// Write-ahead log writer. Each record is:
//   [crc32 (4B)][payload_len (4B)][payload]
// where payload is:
//   [type (1B)][seq (8B)][key_len (4B)][key][value_len (4B)][value]
class WALWriter {
 public:
  explicit WALWriter(std::string path);
  ~WALWriter();

  WALWriter(const WALWriter&) = delete;
  WALWriter& operator=(const WALWriter&) = delete;

  Status Open(bool append);
  Status Append(uint64_t seq, ValueType type, const std::string& key,
                const std::string& value);
  void Close();
  bool IsOpen() const { return open_; }

 private:
  std::string path_;
  std::ofstream out_;
  bool open_ = false;
};

// Reads all valid records from a WAL file. A torn or corrupt tail stops the
// scan without failing the whole recovery: everything before it is kept.
Status RecoverWAL(const std::string& path, std::vector<WALRecord>* records,
                  bool* truncated = nullptr);

}  // namespace minilsm