/*
//@HEADER
// *****************************************************************************
//
//                                lb_manager.cc
//                       DARMA/vt => Virtual Transport
//
// Copyright 2019-2024 National Technology & Engineering Solutions of Sandia, LLC
// (NTESS). Under the terms of Contract DE-NA0003525 with NTESS, the U.S.
// Government retains certain rights in this software.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// * Redistributions of source code must retain the above copyright notice,
//   this list of conditions and the following disclaimer.
//
// * Redistributions in binary form must reproduce the above copyright notice,
//   this list of conditions and the following disclaimer in the documentation
//   and/or other materials provided with the distribution.
//
// * Neither the name of the copyright holder nor the names of its
//   contributors may be used to endorse or promote products derived from this
//   software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Questions? Contact darma@sandia.gov
//
// *****************************************************************************
//@HEADER
*/

#include "vt/config.h"
#include "vt/configs/arguments/app_config.h"
#include "vt/configs/types/types_type.h"
#include "vt/context/context.h"
#include "vt/phase/phase_hook_enum.h"
#include "vt/vrt/collection/balance/baselb/baselb.h"
#include "vt/vrt/collection/balance/lb_invoke/lb_manager.h"
#include "vt/vrt/collection/balance/stats_msg.h"
#include "vt/vrt/collection/balance/read_lb.h"
#include "vt/vrt/collection/balance/lb_type.h"
#include "vt/vrt/collection/balance/node_lb_data.h"
#include "vt/vrt/collection/balance/hierarchicallb/hierlb.h"
#include "vt/vrt/collection/balance/greedylb/greedylb.h"
#include "vt/vrt/collection/balance/rotatelb/rotatelb.h"
#include "vt/vrt/collection/balance/temperedlb/temperedlb.h"
#include "vt/vrt/collection/balance/temperedwmin/temperedwmin.h"
#include "vt/vrt/collection/balance/offlinelb/offlinelb.h"
#include "vt/vrt/collection/balance/lb_data_restart_reader.h"
#include "vt/vrt/collection/balance/zoltanlb/zoltanlb.h"
#include "vt/vrt/collection/balance/randomlb/randomlb.h"
#include "vt/vrt/collection/balance/testserializationlb/testserializationlb.h"
#include "vt/vrt/collection/messages/system_create.h"
#include "vt/vrt/collection/manager.fwd.h"
#include "vt/utils/memory/memory_usage.h"
#include "vt/vrt/collection/balance/model/load_model.h"
#include "vt/vrt/collection/balance/model/naive_persistence.h"
#include "vt/vrt/collection/balance/model/raw_data.h"
#include "vt/vrt/collection/balance/model/proposed_reassignment.h"
#include "vt/phase/phase_manager.h"
#include "vt/vrt/collection/manager.h"
#include "vt/utils/json/json_appender.h"

#if vt_check_enabled(tv)
# include <vt-tv/utility/parse_render.h>
#endif

namespace vt { namespace vrt { namespace collection { namespace balance {

/*static*/ std::unique_ptr<LBManager> LBManager::construct() {
  auto ptr = std::make_unique<LBManager>();
  auto proxy = theObjGroup()->makeCollective<LBManager>(
    ptr.get(), "LBManager"
  );
  proxy.get()->setProxy(proxy);

  ptr->base_model_ = std::make_shared<balance::NaivePersistence>(
    std::make_shared<balance::RawData>()
  );
  ptr->setLoadModel(ptr->base_model_);

  return ptr;
}

LBManager::~LBManager() = default;

LBType LBManager::decideLBToRun(PhaseType phase, bool try_file) {
  vt_debug_print(
    verbose, lb,
    "LBManager::decideLBToRun: phase={}, try_file={}, cached_phase_={}, lb={}\n",
    phase, try_file, cached_phase_, get_lb_names()[cached_lb_]
  );

  if (phase == cached_phase_) {
    return cached_lb_;
  } else {
    cached_phase_ = phase;
  }

  LBType the_lb = LBType::NoLB;

  // --vt_lb is not enabled, thus do not run the load balancer
  if (not theConfig()->vt_lb) {
    return the_lb;
  }

  //--- User-specified map without any change, thus do not run
  if (theConfig()->vt_lb_name == get_lb_names()[LBType::OfflineLB]) {
    if (theLBDataReader()->needsLB(phase)) {
      return LBType::OfflineLB;
    } else {
      return LBType::NoLB;
    }
  }

  auto& spec_file = theConfig()->vt_lb_file_name;
  if (spec_file != "" and try_file) {
    bool const has_spec = ReadLBConfig::openConfig(spec_file);
    if (has_spec) {
      the_lb = ReadLBConfig::getLB(phase);
    }
  } else {
    auto interval = theConfig()->vt_lb_interval;
    vtAssert(interval != 0, "LB Interval must not be 0");
    vt::PhaseType offset = theConfig()->vt_lb_run_lb_first_phase ? 0 : 1;
    if (
      phase % interval == offset ||
      (interval == 1 && phase != 0)
    ) {
      bool name_match = false;
      for (auto&& elm : get_lb_names()) {
        if (elm.second == theConfig()->vt_lb_name) {
          the_lb = elm.first;
          name_match = true;
          break;
        }
      }
      vtAbortIf(
        !name_match,
        fmt::format(
          "LB Name \"{}\" requested does not exist or was not enabled at "
          "compile time",
          theConfig()->vt_lb_name
        )
      );
    }
  }

  // Check if LBDataRestartReader requires to run OfflineLB for a given phase.
  if(the_lb == LBType::OfflineLB && !theLBDataReader()->needsLB(phase)) {
    the_lb = LBType::NoLB;
  }

  vt_debug_print(
    terse, lb,
    "LBManager::decidedLBToRun: phase={}, return lb_={}\n",
    phase, get_lb_names()[the_lb]
  );

  cached_lb_ = the_lb;
  return the_lb;
}

void LBManager::setLoadModel(std::shared_ptr<LoadModel> model) {
  model_ = model;
  auto nlb_data = theNodeLBData();
  model_->setLoads(nlb_data->getNodeLoad(),
                   nlb_data->getNodeComm(),
                   nlb_data->getUserData());
}

void LBManager::defaultPostLBWork(ReassignmentMsg* msg) {
  auto reassignment = msg->reassignment;
  auto phase = msg->phase;
  auto proposed = std::make_shared<ProposedReassignment>(model_, reassignment);

  runInEpochCollective("LBManager::runLB -> computeStats", [this, proposed, phase] {
    auto stats_cb = vt::theCB()->makeBcast<&LBManager::statsHandler>(proxy_);
    before_lb_stats_ = false;
    computeStatistics(proposed, false, phase, stats_cb);
  });

  // Inform the collection manager to rebuild spanning trees if needed
  if (reassignment->global_migration_count != 0) {
    theCollection()->getTypelessHolder().invokeAllGroupConstructors();
  }

  last_phase_info_->migration_count = reassignment->global_migration_count;
  last_phase_info_->ran_lb = true;
  if (theContext()->getNode() == 0) {
    stagePostLBStatistics(stats, last_phase_info_->migration_count);
    commitPhaseStatistics(phase);
  }

  auto const start_time = timing::getCurrentTime();
  applyReassignment(reassignment);
  if (theContext()->getNode() == 0) {
    auto const mig_time = timing::getCurrentTime() - start_time;
    vt_debug_print(
      terse, phase,
      "phase={}: mig_time={}\n",
      phase, mig_time
    );
  }

  // Inform the collection manager to rebuild spanning trees if needed
  if (reassignment->global_migration_count != 0) {
    theCollection()->getTypelessHolder().invokeAllGroupConstructors();
  }

  vt_debug_print(
    terse, lb,
    "LBManager: finished migrations\n"
  );
}

void
LBManager::runLB(PhaseType phase, vt::Callback<ReassignmentMsg> cb) {
  runInEpochCollective("LBManager::runLB -> updateLoads", [this, phase] {
    model_->updateLoads(phase);
  });

  auto base_proxy = lb_instances_["chosen"];
  lb::BaseLB* strat = base_proxy.get();
  auto const* comm = model_->getSymmetricComm();
  if (strat->isCommAware() and comm == nullptr) {
    runInEpochCollective(
      "LBManager::runLB -> makeGraphSymmetric",
      [phase, base_proxy] { makeGraphSymmetric(phase, base_proxy); }
    );
  }

  runInEpochCollective("LBManager::runLB -> computeStats", [this, phase] {
    auto stats_cb = vt::theCB()->makeBcast<&LBManager::statsHandler>(proxy_);
    before_lb_stats_ = true;
    computeStatistics(model_, false, phase, stats_cb);
  });

  if (theContext()->getNode() == 0) {
    stagePreLBStatistics(stats);
  }
  if (comm == nullptr) {
    comm = theNodeLBData()->getNodeComm(phase);
  }
  elm::CommMapType const empty_comm;

  balance::DataMapType empty_data_map;
  balance::DataMapType const* data_map = &empty_data_map;
  auto const& node_data_map = theNodeLBData()->getUserData();
  if (auto iter = node_data_map->find(phase); iter != node_data_map->end()) {
    data_map = &iter->second;
  }

  vt_debug_print(terse, lb, "LBManager: running strategy\n");

  auto const start_time = timing::getCurrentTime();
  auto reassignment = strat->startLB(
    phase, base_proxy, model_.get(), stats, comm ? *comm : empty_comm,
    total_load_from_model, *data_map
  );
  if (theContext()->getNode() == 0) {
    auto const lb_time = timing::getCurrentTime() - start_time;
    vt_debug_print(
      terse, phase,
      "phase={}: lb_time={}\n",
      phase, lb_time
    );
  }
  cb.send(reassignment, phase);
}

void LBManager::selectStartLB(PhaseType phase) {
  namespace ph = std::placeholders;
  auto post_lb_ptr = std::mem_fn(&LBManager::defaultPostLBWork);
  auto post_lb_fn = std::bind(post_lb_ptr, this, ph::_1);
  auto cb = theCB()->makeFunc<ReassignmentMsg>(
    vt::pipe::LifetimeEnum::Once, post_lb_fn
  );
  selectStartLB(phase, cb);
}

void LBManager::selectStartLB(
  PhaseType phase, vt::Callback<ReassignmentMsg> cb
) {
  LBType lb = decideLBToRun(phase, true);
  startLB(phase, lb, cb);
}

void LBManager::startLB(
  PhaseType phase, LBType lb, vt::Callback<ReassignmentMsg> cb
) {
  vt_debug_print(
    normal, lb,
    "LBManager::startLB: phase={}\n", phase
  );

  auto const& this_node = theContext()->getNode();

  if (this_node == 0 and not theConfig()->vt_lb_quiet) {
    vt_debug_print(
      terse, lb,
      "LBManager::startLB: phase={}, balancer={}, name={}\n",
      phase,
      static_cast<typename std::underlying_type<LBType>::type>(lb),
      get_lb_names()[lb]
    );
  }

  last_phase_info_->phase = phase;
  last_phase_info_->lb_type = lb;

  if (lb == LBType::NoLB) {
    last_phase_info_->migration_count = 0;
    last_phase_info_->ran_lb = false;

    runInEpochCollective("LBManager::noLB -> updateLoads", [this, phase] {
      model_->updateLoads(phase);
    });

    runInEpochCollective("LBManager::noLB -> computeStats", [this, phase] {
      before_lb_stats_ = true;
      auto stats_cb = vt::theCB()->makeBcast<&LBManager::statsHandler>(proxy_);
      before_lb_stats_ = true;
      computeStatistics(model_, false, phase, stats_cb);
    });
    if (theContext()->getNode() == 0) {
      stagePreLBStatistics(stats);
      commitPhaseStatistics(phase);
    }
    // nothing to do
    return;
  }

  std::string const lb_name = get_lb_names()[lb];
  switch (lb) {
  case LBType::HierarchicalLB:      lb_instances_["chosen"] = makeLB<lb::HierarchicalLB>(lb_name);      break;
  case LBType::GreedyLB:            lb_instances_["chosen"] = makeLB<lb::GreedyLB>(lb_name);            break;
  case LBType::RotateLB:            lb_instances_["chosen"] = makeLB<lb::RotateLB>(lb_name);            break;
  case LBType::TemperedLB:          lb_instances_["chosen"] = makeLB<lb::TemperedLB>(lb_name);          break;
  case LBType::OfflineLB:           lb_instances_["chosen"] = makeLB<lb::OfflineLB>(lb_name);           break;
  case LBType::RandomLB:            lb_instances_["chosen"] = makeLB<lb::RandomLB>(lb_name);            break;
#   if vt_check_enabled(zoltan)
  case LBType::ZoltanLB:            lb_instances_["chosen"] = makeLB<lb::ZoltanLB>(lb_name);            break;
#   endif
  case LBType::TestSerializationLB: lb_instances_["chosen"] = makeLB<lb::TestSerializationLB>(lb_name); break;
  case LBType::TemperedWMin:        lb_instances_["chosen"] = makeLB<lb::TemperedWMin>(lb_name);        break;
  case LBType::NoLB:
    vtAssert(false, "LBType::NoLB is not a valid LB for collectiveImpl");
    break;
  default:
    vtAssert(false, "A valid LB must be passed to collectiveImpl");
    break;
  }

  proxy_[theContext()->getNode()].template invoke<&LBManager::runLB>(phase, cb);
}

/*static*/
void LBManager::printLBArgsHelp(LBType lb) {
  auto sep = fmt::format("{}{:-^120}{}\n", debug::bd_green(), "", debug::reset());
  fmt::print("{}", sep);
  fmt::print(
    "{}{}LB arguments for {}{}{}:\n",
    debug::vtPre(), debug::green(), debug::magenta(),
    get_lb_names()[lb], debug::reset()
  );
  fmt::print("{}", sep);
  fmt::print("\n");

  std::unordered_map<std::string, std::string> help;

  switch (lb) {
  case LBType::HierarchicalLB:
    help = lb::HierarchicalLB::getInputKeysWithHelp();
    break;
  case LBType::GreedyLB:
    help = lb::GreedyLB::getInputKeysWithHelp();
    break;
  case LBType::RotateLB:
    help = lb::RotateLB::getInputKeysWithHelp();
    break;
  case LBType::TemperedLB:
    help = lb::TemperedLB::getInputKeysWithHelp();
    break;
  case LBType::TemperedWMin:
    help = lb::TemperedWMin::getInputKeysWithHelp();
    break;
  case LBType::RandomLB:
    help = lb::RandomLB::getInputKeysWithHelp();
    break;
  case LBType::OfflineLB:
    help = lb::OfflineLB::getInputKeysWithHelp();
    break;
# if vt_check_enabled(zoltan)
  case LBType::ZoltanLB:
    help = lb::ZoltanLB::getInputKeysWithHelp();
    break;
# endif
  case LBType::TestSerializationLB:
    help = lb::TestSerializationLB::getInputKeysWithHelp();
    break;
  case LBType::NoLB:
    // deliberately skip retrieving arguments
    break;
  default:
    fmt::print("Documentation has not been provided for this LB.\n\n");
    return;
    break;
  }

  if (help.size() > 0) {
    for (auto &arg_help : help) {
      fmt::print(
        "{}Argument: {}{}{}",
        debug::yellow(), debug::red(), arg_help.first, debug::reset()
      );
      fmt::print("{}{}{}\n", debug::reset(), arg_help.second, debug::reset());
    }
  } else {
    fmt::print("No LB arguments are supported by this load balancer.\n\n");
  }
}

/*static*/
void LBManager::printLBArgsHelp(std::string lb_name) {
  if (lb_name.compare("NoLB") == 0) {
    for (auto&& lb : vrt::collection::balance::get_lb_names()) {
      vrt::collection::balance::LBManager::printLBArgsHelp(lb.first);
    }
  } else {
    for (auto&& lb : vrt::collection::balance::get_lb_names()) {
      if (lb_name == lb.second) {
        vrt::collection::balance::LBManager::printLBArgsHelp(lb.first);
        break;
      }
    }
  }
}

void LBManager::startup() {
  last_phase_info_ = std::make_unique<lb::PhaseInfo>();

  thePhase()->registerHookUnsynchronized(phase::PhaseHook::Start, []{
    thePhase()->setStartTime();
  });

  thePhase()->registerHookUnsynchronized(phase::PhaseHook::EndPostMigration, [this]{
    auto const phase = thePhase()->getCurrentPhase();
    thePhase()->printSummary(last_phase_info_.get());
    theLBManager()->finishedLB(phase);
  });

  #if vt_check_enabled(trace_enabled)
  write_stats_event_ = theTrace()->registerUserEventColl("write_lb_stats");
  #endif
}

void LBManager::destroyLB() {
  // Destruct the objgroup that was used for LB
  if (destroy_lb_ != nullptr) {
    destroy_lb_();
    destroy_lb_ = nullptr;
  }
}

void LBManager::finalize() {
  closeStatisticsFile();
}

void LBManager::fatalError() {
  // make flush occur on all statistics collected immediately
  closeStatisticsFile();
}

#if vt_check_enabled(tv)
struct GatherTVInfo {
  std::unordered_map<NodeType, tv::Rank> rank_map;
  std::unordered_map<ElementIDType, tv::ObjectInfo> info;
  PhaseType phase = 0;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s | rank_map | info | phase;
  }

  friend GatherTVInfo operator+(GatherTVInfo a1, GatherTVInfo const& a2) {
    for (auto& [node, rank] : a2.rank_map) {
      a1.rank_map[node] = rank;
    }
    for (auto& [elm, oi] : a2.info) {
      a1.info[elm] = oi;
    }
    return a1;
  }
};


static void collectTVData(GatherTVInfo& gather) {
  using tv::utility::ParseRender;
  ParseRender pr{theConfig()->vt_tv_config_file};
  auto info = std::make_unique<tv::Info>(
    std::move(gather.info),
    std::move(gather.rank_map)
  );
  pr.parseAndRender(gather.phase, std::move(info));
}

void gatherTVGlobal(PhaseType phase, objgroup::proxy::Proxy<LBManager> &proxy) {
  vt::runInEpochCollective([&]{
    auto phase_work = theNodeLBData()->getLBData()->toTV(phase);
    auto object_info = theNodeLBData()->getLBData()->getObjInfo(phase);
    std::unordered_map<PhaseType, vt::tv::PhaseWork> map;
    map[phase] = std::move(*phase_work);
    auto this_node = theContext()->getNode();
    vt::tv::Rank r{this_node, std::move(map)};
    std::unordered_map<NodeType, tv::Rank> rank_map;
    rank_map[this_node] = std::move(r);
    GatherTVInfo gather{rank_map, object_info, phase};
    proxy.reduce<collectTVData, vt::collective::PlusOp>(0, std::move(gather));
  });
}
#endif

void LBManager::finishedLB(PhaseType phase) {
  vt_debug_print(
    normal, lb,
    "finishedLB\n"
  );

  theNodeLBData()->startIterCleanup(phase, model_->getNumPastPhasesNeeded());
  theNodeLBData()->outputLBDataForPhase(phase);

  destroyLB();

#if vt_check_enabled(tv)
  if (theConfig()->vt_tv) {
    gatherTVGlobal(phase, proxy_);
  }
#endif
}

void LBManager::statsHandler(std::vector<balance::LoadData> const& in_stat_vec) {
  // use the raw loads if they were computed, otherwise fall back on model loads
  lb::Statistic rank_statistic = lb::Statistic::Rank_load_modeled;
  lb::Statistic obj_statistic  = lb::Statistic::Object_load_modeled;
  for (auto&& st : in_stat_vec) {
    if (st.stat_ == lb::Statistic::Rank_load_raw) {
      rank_statistic = lb::Statistic::Rank_load_raw;
      obj_statistic = lb::Statistic::Object_load_raw;
    }
  }

  for (auto&& st : in_stat_vec) {
    auto stat     = st.stat_;
    auto max      = st.max();
    auto min      = st.min();
    auto avg      = st.avg();
    auto sum      = st.sum();
    auto npr      = st.npr();
    auto car      = st.N_;
    auto imb      = st.I();
    auto var      = st.var();
    auto stdv     = st.stdv();
    auto skew     = st.skew();
    auto krte     = st.krte();

    stats[stat][lb::StatisticQuantity::max] = max;
    stats[stat][lb::StatisticQuantity::min] = min;
    stats[stat][lb::StatisticQuantity::avg] = avg;
    stats[stat][lb::StatisticQuantity::sum] = sum;
    stats[stat][lb::StatisticQuantity::npr] = npr;
    stats[stat][lb::StatisticQuantity::car] = car;
    stats[stat][lb::StatisticQuantity::var] = var;
    stats[stat][lb::StatisticQuantity::npr] = npr;
    stats[stat][lb::StatisticQuantity::imb] = imb;
    stats[stat][lb::StatisticQuantity::std] = stdv;
    stats[stat][lb::StatisticQuantity::skw] = skew;
    stats[stat][lb::StatisticQuantity::kur] = krte;

    if (stat == rank_statistic) {
      if (before_lb_stats_) {
        last_phase_info_->max_load = max;
        last_phase_info_->avg_load = avg;
        last_phase_info_->imb_load = imb;
      } else {
        last_phase_info_->max_load_post_lb = max;
        last_phase_info_->avg_load_post_lb = avg;
        last_phase_info_->imb_load_post_lb = imb;
      }
    } else if (stat == obj_statistic and before_lb_stats_) {
      last_phase_info_->max_obj = max;
    }

    if (theContext()->getNode() == 0) {
      vt_debug_print(
        normal, lb,
        "LBManager: Statistic={}: "
        " max={:.2f}, min={:.2f}, sum={:.2f}, avg={:.2f}, var={:.2f},"
        " stdev={:.2f}, nproc={}, cardinality={} skewness={:.2f}, kurtosis={:.2f},"
        " npr={}, imb={:.2f}, num_stats={}\n",
        lb::get_lb_stat_names()[stat],
        max, min, sum, avg, var, stdv, npr, car, skew, krte, npr, imb,
        stats.size()
      );
    }
  }
}

void LBManager::replayStatsHandler(
  std::vector<balance::LoadData> const& in_stat_vec
) {
  statsHandler(in_stat_vec);
  if (theContext()->getNode() == 0) {
    stagePostLBStatistics(stats, last_phase_info_->migration_count);
    commitPhaseStatistics(last_phase_info_->phase);
  }
}

void LBManager::stagePreLBStatistics(const StatisticMapType &statistics) {
  // Statistics output when LB is enabled and appropriate flag is enabled
  if (theContext()->getNode() != 0 or !theConfig()->vt_lb_statistics) {
    return;
  }

  nlohmann::json j;
  j["pre-LB"] = lb::jsonifyPhaseStatistics(statistics);


  #if vt_check_enabled(ldms)
  j["ts"] = MPI_Wtime();
  theNodeLBData()->writeJSONToLDMS(j);
  #endif

  if (!statistics_writer_) {
    createStatisticsFile();
  }

  using JSONAppender = util::json::Appender<std::ofstream>;
  auto writer = static_cast<JSONAppender*>(statistics_writer_.get());
  writer->stageObject(j);
}

static bool shouldWritePhaseStatistics(PhaseType phase) {
  auto const freq = theConfig()->vt_lb_statistics_freq;
  return theContext()->getNode() == 0 and theConfig()->vt_lb_statistics and
    freq > 0 and phase % freq == 0;
}

void LBManager::stagePostLBStatistics(
  const StatisticMapType &statistics, int32_t migration_count
) {
  // The writer merges staged fields until a phase is committed. A later
  // NoLB phase has no post-LB fields to overwrite those of a skipped phase.
  if (not shouldWritePhaseStatistics(last_phase_info_->phase)) {
    return;
  }

  nlohmann::json j;
  j["post-LB"] = lb::jsonifyPhaseStatistics(statistics);
  j["migration count"] = migration_count;

  if (!statistics_writer_) {
    createStatisticsFile();
  }

  using JSONAppender = util::json::Appender<std::ofstream>;
  auto writer = static_cast<JSONAppender*>(statistics_writer_.get());
  writer->stageObject(j);
}

void LBManager::commitPhaseStatistics(PhaseType phase) {
  if (not shouldWritePhaseStatistics(phase)) {
    return;
  }

  #if vt_check_enabled(trace_enabled)
  theTrace()->addUserEventBracketedBegin(write_stats_event_);
  #endif

  vt_debug_print(
    terse, lb,
    "LBManager::outputStatisticsForPhase: phase={}\n", phase
  );

  nlohmann::json j;
  j["id"] = phase;
#if vt_check_enabled(ldms)
  j["ts"] = MPI_Wtime();

  theNodeLBData()->writeJSONToLDMS(j);
#endif

  if (!statistics_writer_) {
    createStatisticsFile();
  }

  using JSONAppender = util::json::Appender<std::ofstream>;
  auto writer = static_cast<JSONAppender*>(statistics_writer_.get());
  writer->stageObject(j);
  writer->commitStaged();

  #if vt_check_enabled(trace_enabled)
  theTrace()->addUserEventBracketedEnd(write_stats_event_);
  #endif
}

balance::LoadData reduceVec(
  lb::Statistic stat, std::vector<balance::LoadData>&& vec
) {
  balance::LoadData reduce_ld(stat, 0.0);
  if (vec.size() == 0) {
    return reduce_ld;
  } else {
    for (std::size_t i = 1; i < vec.size(); i++) {
      vec[0] = vec[0] + vec[i];
    }
    return vec[0];
  }
}

void LBManager::computeStatistics(
  std::shared_ptr<LoadModel> model, bool comm_collectives, PhaseType phase,
  vt::Callback<std::vector<balance::LoadData>> cb
) {
  vt_debug_print(
    normal, lb,
    "computeStatistics\n"
  );

  const balance::PhaseOffset when = {
    balance::PhaseOffset::NEXT_PHASE, balance::PhaseOffset::WHOLE_PHASE
  };

  total_load_from_model = 0.;
  std::vector<balance::LoadData> obj_load_model;
  for (auto elm : *model) {
    auto work = model->getModeledLoad(elm, when);
    obj_load_model.emplace_back(
      LoadData{lb::Statistic::Object_load_modeled, work}
    );
    total_load_from_model += work;
  }

  LoadType total_load_raw = 0.;
  std::vector<balance::LoadData> obj_load_raw;
  if (model->hasRawLoad()) {
    for (auto elm : *model) {
      auto raw_load = model->getRawLoad(elm, when);
      obj_load_raw.emplace_back(
        LoadData{lb::Statistic::Object_load_raw, raw_load}
      );
      total_load_raw += raw_load;
    }
  }

  std::vector<LoadData> lstats;
  lstats.emplace_back(
    LoadData{lb::Statistic::Rank_load_modeled, total_load_from_model}
  );
  lstats.emplace_back(reduceVec(
    lb::Statistic::Object_load_modeled, std::move(obj_load_model)
  ));

  if (strategy_specific_model_) {
    LoadType rank_strat_specific_load = 0.;
    std::vector<balance::LoadData> obj_strat_specific_load;
    for (auto elm : *strategy_specific_model_) {
      auto work = strategy_specific_model_->getModeledLoad(elm, when);
      obj_strat_specific_load.emplace_back(
        LoadData{lb::Statistic::Object_strategy_specific_load_modeled, work}
      );
      rank_strat_specific_load += work;
    }

    lstats.emplace_back(
      LoadData{lb::Statistic::Rank_strategy_specific_load_modeled,
      rank_strat_specific_load}
    );
    lstats.emplace_back(reduceVec(
      lb::Statistic::Object_strategy_specific_load_modeled,
      std::move(obj_strat_specific_load)
    ));
  }

  if (model->hasRawLoad()) {
    lstats.emplace_back(
      LoadData{lb::Statistic::Rank_load_raw, total_load_raw}
    );
    lstats.emplace_back(reduceVec(
      lb::Statistic::Object_load_raw, std::move(obj_load_raw)
    ));
  }

  double comm_load = 0.0;
  std::vector<balance::LoadData> obj_comm;
  auto const* symmetric = model->getSymmetricComm();
  auto const* comm = symmetric ?
    symmetric : theNodeLBData()->getNodeComm(phase);
  elm::CommMapType const empty_comm;
  auto const this_node = theContext()->getNode();
  for (auto const& elm : comm ? *comm : empty_comm) {
    // Both endpoints need the edge for balancing. Count its volume only once.
    if (
      symmetric and elm.first.cat_ == elm::CommCategory::SendRecv and
      elm.first.fromObj().curr_node != this_node
    ) {
      continue;
    }
    // Only count object-to-object direct edges in the Object_comm statistics
    if (elm.first.cat_ == elm::CommCategory::SendRecv and not elm.first.selfEdge()) {
      obj_comm.emplace_back(LoadData{lb::Statistic::Object_comm, elm.second.bytes});
    }

    if (not comm_collectives and isCollectiveComm(elm.first.cat_)) {
      continue;
    }
    if (elm.first.onNode() or elm.first.selfEdge()) {
      continue;
    }
    //vt_print(lb, "comm_load={}, elm={}\n", comm_load, elm.second.bytes);
    comm_load += elm.second.bytes;
  }

  lstats.emplace_back(LoadData{lb::Statistic::Rank_comm, comm_load});
  if (symmetric and obj_comm.empty()) {
    // A rank with only incoming edges contributes no samples. A zero-byte
    // sample would change the global edge count, minimum and mean.
    lstats.emplace_back().stat_ = lb::Statistic::Object_comm;
  } else {
    lstats.emplace_back(reduceVec(
      lb::Statistic::Object_comm, std::move(obj_comm)
    ));
  }

  proxy_.reduce<collective::PlusOp>(cb, std::move(lstats));
}

bool LBManager::isCollectiveComm(elm::CommCategory cat) const {
  bool is_collective =
    cat == elm::CommCategory::Broadcast or
    cat == elm::CommCategory::CollectionToNodeBcast or
    cat == elm::CommCategory::NodeToCollectionBcast;
  return is_collective;
}

void LBManager::createStatisticsFile() {
  if (theConfig()->vt_lb_statistics and theContext()->getNode() == 0) {
    auto const file_name = theConfig()->getLBStatisticsFile();
    auto const compress = theConfig()->vt_lb_statistics_compress;

    vt_debug_print(
      normal, lb,
      "LBManager::createStatsFile: file={}\n", file_name
    );

    auto const dir = theConfig()->vt_lb_statistics_dir;
    // Node 0 creates the directory
    if (
      theContext()->getNode() == 0 and
      not dir.empty() and not created_lbstats_dir_
    ) {
      int flag = mkdir(dir.c_str(), S_IRWXU);
      if (flag < 0 && errno != EEXIST) {
        throw std::runtime_error("Failed to create directory: " + dir);
      }
      created_lbstats_dir_ = true;
    }

    using JSONAppender = util::json::Appender<std::ofstream>;

    if (not statistics_writer_) {
      nlohmann::json metadata;
      metadata["type"] = "LBStatsfile";
      statistics_writer_ = std::make_unique<JSONAppender>(
        "phases", metadata, file_name, compress
      );
    }
  }
}

void LBManager::closeStatisticsFile() {
  statistics_writer_ = nullptr;
}

// Go through the comm graph and extract out paired SendRecv edges that are
// not self-send and have a non-local edge
std::unordered_map<NodeType, lb::BaseLB::ElementCommType>
getSharedEdges(elm::CommMapType const& comm_data) {
  auto const this_node = theContext()->getNode();
  std::unordered_map<NodeType, lb::BaseLB::ElementCommType> shared_edges;

  vt_debug_print(
    verbose, lb, "getSharedEdges: comm size={}\n", comm_data.size()
  );

  for (auto&& elm : comm_data) {
    if (
      elm.first.commCategory() == elm::CommCategory::SendRecv and
      not elm.first.selfEdge()
    ) {
      auto from = elm.first.fromObj();
      auto to = elm.first.toObj();

      auto from_node = from.curr_node;
      auto to_node = to.curr_node;

      vt_debug_print(
        verbose, temperedwmin, "getSharedEdges: elm: from={}, to={}\n",
        from, to
      );

      vtAssert(
        from_node == this_node or to_node == this_node,
        "One node must involve this node"
      );

      if (from_node != this_node) {
        shared_edges[from_node][elm.first] = elm.second;
      } else if (to_node != this_node) {
        shared_edges[to_node][elm.first] = elm.second;
      }
    }
  }

  return shared_edges;
}

void makeGraphSymmetric(
  PhaseType phase, objgroup::proxy::Proxy<lb::BaseLB> proxy
) {
  auto iter = theNodeLBData()->getNodeComm()->find(phase);
  if (iter == theNodeLBData()->getNodeComm()->end()) {
    return;
  }

  auto shared_edges = getSharedEdges(iter->second);

  for (auto&& elm : shared_edges) {
    proxy[elm.first].send<lb::CommMsg, &lb::BaseLB::recvSharedEdges>(
      elm.second
    );
  }
}

}}}} /* end namespace vt::vrt::collection::balance */
