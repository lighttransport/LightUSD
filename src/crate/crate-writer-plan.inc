// SPDX-License-Identifier: Apache-2.0
// Private, same-process encoded-operation scratch. Never a persisted format.
// Replay uses the ordinary commit stages so dedup compares FINAL raw bytes.

  struct PreparedLogSource final : LazyArraySource {
    SpillVec<uint8_t>::ReadView view;
    const uint8_t* base() const override { return view.data(); }
    size_t size() const override { return view.size(); }
    CrateVersion version() const override { return CrateVersion{0, 8, 0}; }
    bool is_mmapped() const override { return view.is_mapped(); }
    bool MaterializeArray(const LazyArrayRef&, Value*) const override { return false; }
    void DiscardRange(uint64_t offset, uint64_t count) const override {
#if defined(LIGHTUSD_PLAN_HAVE_MMAP)
      if (!view.is_mapped() || offset >= size()) return;
      const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
      if (!page || page > size()) return;
      const uint64_t end = offset + std::min<uint64_t>(count, size() - offset);
      const uint64_t lo = (offset + page - 1) / page * page;
      const uint64_t hi = end / page * page;
      if (hi > lo) (void)::madvise(const_cast<uint8_t*>(base() + lo),
                                  static_cast<size_t>(hi - lo), MADV_DONTNEED);
#else
      (void)offset; (void)count;
#endif
    }
  };
  std::unique_ptr<SpillVec<uint8_t>> prepared_log_;
  size_t prepared_batches_ = 0;
  size_t prepared_contexts_ = 0;
  bool prepared_continuation_ = false;
  bool preparing_plan_ = false;

  bool PlanPut(const void* bytes, size_t count);
  template<class T> bool PlanPod(const T& value) {
    static_assert(std::is_trivially_copyable<T>::value, "scratch POD required");
    return PlanPut(&value, sizeof(value));
  }
  bool PlanString(std::string_view value) {
    return PlanPod(uint64_t(value.size())) && PlanPut(value.data(), value.size());
  }
  template<class T> bool PlanVector(const std::vector<T>& values) {
    return PlanPod(uint64_t(values.size())) &&
        PlanPut(values.data(), values.size() * sizeof(T));
  }

  bool SavePreparedContext(const WorkerCtx& w);

  bool FlushPreparedContext(WorkerCtx& w);

  struct PlanReader {
    std::shared_ptr<PreparedLogSource> source;
    size_t at = 0;
    bool good = true;
    const uint8_t* span(uint64_t n) {
      if (!good || n > source->size() - at) { good = false; return nullptr; }
      const uint8_t* p = source->base() + at;
      at += static_cast<size_t>(n);
      return p;
    }
    template<class T> bool pod(T* value) {
      const uint8_t* p = span(sizeof(T));
      if (p) std::memcpy(value, p, sizeof(T));
      return good;
    }
    uint64_t count() { uint64_t n = 0; pod(&n); return n; }
    std::string string() {
      const uint64_t n = count();
      const uint8_t* p = span(n);
      return p ? std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(n))
               : std::string();
    }
    template<class T> bool vector(std::vector<T>* values) {
      const uint64_t n = count();
      if (n > (source->size() - at) / sizeof(T)) { good = false; return false; }
      const uint8_t* p = span(n * sizeof(T));
      if (!p) return false;
      values->resize(static_cast<size_t>(n));
      if (n) std::memcpy(values->data(), p, static_cast<size_t>(n) * sizeof(T));
      return good;
    }
  };

  bool LoadPreparedContext(PlanReader& r, WorkerCtx& w, bool* continuation);

  void FixPreparedInstances(WorkerCtx& w,
                             const std::unordered_set<std::string>& cleared);

public:
  bool HasPreparedBatches() const {
    return prepared_log_ && prepared_contexts_ && result_.error.empty();
  }
  void ReleasePreparedLog() {
    prepared_log_.reset(); prepared_contexts_ = 0; prepared_batches_ = 0;
  }
  CrateWriteResult PreparedFailure(const std::string& fallback) const {
    CrateWriteResult result = result_;
    result.success = false;
    if (result.error.empty()) result.error = fallback;
    return result;
  }
  bool StreamPrepareBatch(Layer& batch, const std::vector<uint8_t>& spine,
      const std::vector<uint8_t>& repeated,
      const std::unordered_map<std::string, std::vector<std::string>>& children);

  bool ReplayPrepared(const std::vector<std::string>& cleared_prototypes);
private:
