// ScratchVector<T>: vetor temporário emprestado de um pool por thread.
//
// Para listas de trabalho que nascem e morrem dentro de uma função chamada a
// cada quadro (ex.: `graph.collectSubtree(root, ids)`). Um `std::vector` local
// cresce por dobra (1, 2, 4, 8…) e devolve tudo ao heap no fim da função:
// ~6 alocações por chamada numa cena de 40 objetos, todo quadro. O empréstimo
// devolve o vetor vazio ao pool com a capacidade guardada; em regime, zero.
//
// Seguro com aninhamento (cada empréstimo vivo tem o seu vetor) e entre
// threads (pool thread_local). Não guarde a referência depois do escopo.
// Equivalente nativo do ArrayPool<T> usado no lado C# (CONVENCOES.md §3).
#pragma once

#include <memory>
#include <vector>

namespace ae {

template <class T> class ScratchVector final {
public:
  ScratchVector() : vector_(acquire()) {}
  ~ScratchVector() {
    vector_->clear(); // destrói os elementos, mantém a capacidade
    freeList().push_back(vector_);
  }
  ScratchVector(const ScratchVector &) = delete;
  ScratchVector &operator=(const ScratchVector &) = delete;

  std::vector<T> &operator*() noexcept { return *vector_; }
  std::vector<T> *operator->() noexcept { return vector_; }

private:
  struct Pool {
    std::vector<std::unique_ptr<std::vector<T>>> owned;
    std::vector<std::vector<T> *> free;
  };
  static Pool &pool() {
    thread_local Pool instance;
    return instance;
  }
  static std::vector<std::vector<T> *> &freeList() { return pool().free; }
  static std::vector<T> *acquire() {
    auto &state = pool();
    if (!state.free.empty()) {
      std::vector<T> *vector = state.free.back();
      state.free.pop_back();
      return vector;
    }
    // Só na primeira vez em cada nível de aninhamento por thread.
    state.owned.push_back(std::make_unique<std::vector<T>>());
    state.free.reserve(state.owned.size());
    return state.owned.back().get();
  }

  std::vector<T> *vector_;
};

} // namespace ae
