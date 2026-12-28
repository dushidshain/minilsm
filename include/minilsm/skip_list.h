#pragma once

#include <cstdint>
#include <random>
#include <utility>
#include <vector>

namespace minilsm {

// A single-writer, multi-reader (externally synchronized) skiplist.
// Keys are kept in ascending order according to Comparator.
template <typename Key, typename Value, typename Comparator>
class SkipList {
 private:
  struct Node {
    Key key;
    Value value;
    std::vector<Node*> next;
    Node(const Key& k, const Value& v, int level)
        : key(k), value(v), next(static_cast<size_t>(level), nullptr) {}
  };

 public:
  class Iterator {
   public:
    Iterator() : node_(nullptr) {}
    explicit Iterator(Node* node) : node_(node) {}

    bool Valid() const { return node_ != nullptr; }
    const Key& key() const { return node_->key; }
    const Value& value() const { return node_->value; }
    void Next() {
      if (node_ != nullptr) node_ = node_->next[0];
    }

   private:
    Node* node_;
  };

  explicit SkipList(Comparator cmp = Comparator(), int max_height = 12)
      : head_(new Node(Key(), Value(), max_height)),
        max_height_(max_height),
        level_(1),
        size_(0),
        rng_(0x9e3779b9u),
        cmp_(cmp) {}

  ~SkipList() {
    Node* cur = head_;
    while (cur != nullptr) {
      Node* next = cur->next[0];
      delete cur;
      cur = next;
    }
  }

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  void Insert(const Key& key, const Value& value) {
    std::vector<Node*> prev(static_cast<size_t>(max_height_), nullptr);
    Node* x = head_;
    for (int i = level_ - 1; i >= 0; --i) {
      while (x->next[static_cast<size_t>(i)] != nullptr &&
             cmp_(x->next[static_cast<size_t>(i)]->key, key)) {
        x = x->next[static_cast<size_t>(i)];
      }
      prev[static_cast<size_t>(i)] = x;
    }

    int node_level = RandomLevel();
    if (node_level > level_) {
      for (int i = level_; i < node_level; ++i) {
        prev[static_cast<size_t>(i)] = head_;
      }
      level_ = node_level;
    }

    Node* node = new Node(key, value, node_level);
    for (int i = 0; i < node_level; ++i) {
      node->next[static_cast<size_t>(i)] = prev[static_cast<size_t>(i)]->next[static_cast<size_t>(i)];
      prev[static_cast<size_t>(i)]->next[static_cast<size_t>(i)] = node;
    }
    ++size_;
  }

  // Returns the first node whose key is >= target.
  Iterator Seek(const Key& target) const {
    Node* x = head_;
    for (int i = level_ - 1; i >= 0; --i) {
      while (x->next[static_cast<size_t>(i)] != nullptr &&
             cmp_(x->next[static_cast<size_t>(i)]->key, target)) {
        x = x->next[static_cast<size_t>(i)];
      }
    }
    return Iterator(x->next[0]);
  }

  Iterator Begin() const { return Iterator(head_->next[0]); }

  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }

 private:
  int RandomLevel() {
    int level = 1;
    while (level < max_height_ && (rng_() & 3u) == 0u) {
      ++level;
    }
    return level;
  }

  Node* head_;
  int max_height_;
  int level_;
  size_t size_;
  std::mt19937 rng_;
  Comparator cmp_;
};

}  // namespace minilsm