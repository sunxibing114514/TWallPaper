// Minimal RAII wrappers: no third-party dependency (no WRL/wil).
#pragma once
#include <windows.h>

#include <cstddef>

namespace tw {

class UniqueHandle {
 public:
  UniqueHandle() = default;
  explicit UniqueHandle(HANDLE h) : h_(h) {}
  ~UniqueHandle() { reset(); }
  UniqueHandle(UniqueHandle&& o) noexcept : h_(o.release()) {}
  UniqueHandle& operator=(UniqueHandle&& o) noexcept {
    if (this != &o) reset(o.release());
    return *this;
  }
  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;

  HANDLE get() const { return h_; }
  explicit operator bool() const { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
  HANDLE release() {
    HANDLE t = h_;
    h_ = nullptr;
    return t;
  }
  void reset(HANDLE h = nullptr) {
    if (h_ && h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    h_ = h;
  }

 private:
  HANDLE h_ = nullptr;
};

template <class T>
class ComPtr {
 public:
  ComPtr() = default;
  ComPtr(std::nullptr_t) {}
  ComPtr(const ComPtr& o) : p_(o.p_) {
    if (p_) p_->AddRef();
  }
  ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  ~ComPtr() { reset(); }

  ComPtr& operator=(const ComPtr& o) {
    if (this != &o) {
      if (o.p_) o.p_->AddRef();
      reset();
      p_ = o.p_;
    }
    return *this;
  }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) {
      reset();
      p_ = o.p_;
      o.p_ = nullptr;
    }
    return *this;
  }

  T* get() const { return p_; }
  T* operator->() const { return p_; }
  explicit operator bool() const { return p_ != nullptr; }
  bool operator==(std::nullptr_t) const { return p_ == nullptr; }
  bool operator!=(std::nullptr_t) const { return p_ != nullptr; }
  bool operator==(const ComPtr& o) const { return p_ == o.p_; }
  bool operator!=(const ComPtr& o) const { return p_ != o.p_; }

  void reset() {
    if (p_) {
      p_->Release();
      p_ = nullptr;
    }
  }
  T* detach() {
    T* t = p_;
    p_ = nullptr;
    return t;
  }
  void attach(T* t) {
    reset();
    p_ = t;
  }
  // Out-parameter helper (releases current value first).
  T** put() {
    reset();
    return &p_;
  }
  void** put_void() {
    reset();
    return reinterpret_cast<void**>(&p_);
  }
  template <class U>
  HRESULT as(ComPtr<U>& out) const {
    if (!p_) return E_POINTER;
    return p_->QueryInterface(__uuidof(U), out.put_void());
  }

 private:
  T* p_ = nullptr;
};

// Releases a COM pointer at scope exit without taking ownership of the variable.
template <class T>
class ComRelease {
 public:
  explicit ComRelease(T*& p) : p_(p) {}
  ~ComRelease() {
    if (p_) {
      p_->Release();
      p_ = nullptr;
    }
  }

 private:
  T*& p_;
};

}  // namespace tw
