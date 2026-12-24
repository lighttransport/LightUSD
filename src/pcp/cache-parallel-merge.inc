// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// LightUSD - PCP Cache parallel worker merge helpers.
// Included inside Cache::Impl.

  void MergeWorkerIndex(Impl &w, const std::string &key) ;

  void MergeSources(Impl &w, size_t seed_stack_count, size_t seed_pool_count) ;

  // Add the issues warm workers found to issues_, in an order that does not
  // depend on scheduling.
  void AdoptWorkerIssues(std::vector<CompositionIssue> found);

  // Payloads that warm workers left unloaded. Held until the structure walk
  // has registered the instances (AdoptWarmDeferredPayloads).
  std::set<std::string> warm_deferred_payloads_;
  void AdoptWarmDeferredPayloads();
