/*
//@HEADER
// *****************************************************************************
//
//                              workload_replay.cc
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
#include "vt/vrt/collection/balance/workload_replay.h"
#include "vt/vrt/collection/balance/lb_data_holder.h"
#include "vt/vrt/collection/balance/lb_invoke/lb_manager.h"
#include "vt/vrt/collection/balance/model/naive_persistence.h"
#include "vt/vrt/collection/balance/model/raw_data.h"
#include "vt/phase/phase_manager.h"
#include "vt/utils/json/json_reader.h"

#include <nlohmann-vt/json.hpp>

#include <set>
#include <unordered_set>

namespace vt { namespace vrt { namespace collection {
namespace balance { namespace replay {

namespace {

// Replay selects the input data and phase before relocating the workloads.
// Keep that snapshot when LBManager installs the model and starts the LB.
// The simulated phase may differ from the input phase under phase_mod.
struct ReplayPhase : ComposedModel {
  using ComposedModel::ComposedModel;

  void setLoads(
    std::unordered_map<PhaseType, LoadMapType> const*,
    std::unordered_map<PhaseType, CommMapType> const*,
    std::unordered_map<PhaseType, DataMapType> const*
  ) override { }

  void updateLoads(PhaseType) override { }
};

// An input file can contain either end of a directed edge. Neither the file
// rank nor the object's home necessarily describes the replayed placement.
// Use the home ranks as a distributed directory for the endpoints we need.
struct ReplayComm {
  using ObjectSet = std::unordered_set<ElementIDStruct>;
  using Locations = std::unordered_map<ElementIDStruct, NodeType>;

  void setHasComm(bool has_comm) {
    has_comm_ = has_comm;
  }

  void recordLocations(Locations const& locations) {
    locations_.insert(locations.begin(), locations.end());
  }

  void resolveEndpoints(NodeType requester, ObjectSet const& objects) {
    Locations reply;
    for (auto const& obj : objects) {
      if (auto it = locations_.find(obj); it != locations_.end()) {
        reply.insert(*it);
      }
    }
    if (not reply.empty()) {
      proxy_[requester].send<&ReplayComm::recordLocations>(reply);
    }
  }

  void receiveEdges(CommMapType const& edges) {
    // Both endpoints may have recorded the same directed edge.
    comm_.insert(edges.begin(), edges.end());
  }

  void updateEndpoint(ElementIDStruct& obj) const {
    if (obj.id != no_element_id) {
      auto const it = locations_.find(obj);
      obj.curr_node = it == locations_.end() ? obj.getHomeNode() : it->second;
    }
  }

  void redistribute(
    LoadModel& placement, CommMapType const& recorded, bool symmetric
  ) {
    // Skip the directory exchange for load-only inputs. A local check would
    // miss ranks that have no recorded edges but will receive some.
    runInEpochCollective("ReplayComm -> check for edges", [&] {
      proxy_.allreduce<&ReplayComm::setHasComm, collective::OrOp>(
        not recorded.empty()
      );
    });
    if (not has_comm_) {
      return;
    }

    auto const here = theContext()->getNode();
    // Redistribute a symmetric edge only from its old sender. A raw input
    // file, on the other hand, may be the only copy of an incoming edge.
    auto const is_replica = [=](elm::CommKey const& edge) {
      return symmetric and edge.commCategory() == elm::CommCategory::SendRecv
        and edge.fromObj().curr_node != here;
    };
    runInEpochCollective("ReplayComm -> register locations", [&] {
      std::unordered_map<NodeType, Locations> updates;
      for (auto obj : placement) {
        if (obj.getHomeNode() != here) {
          updates[obj.getHomeNode()].emplace(obj, here);
        }
      }
      for (auto const& [home, locations] : updates) {
        proxy_[home].send<&ReplayComm::recordLocations>(locations);
      }
    });

    runInEpochCollective("ReplayComm -> resolve endpoints", [&] {
      std::unordered_map<NodeType, ObjectSet> requests;
      for (auto const& edge : recorded) {
        if (is_replica(edge.first)) {
          continue;
        }
        for (auto obj : {edge.first.fromObj(), edge.first.toObj()}) {
          if (obj.id != no_element_id and obj.getHomeNode() != here) {
            requests[obj.getHomeNode()].insert(obj);
          }
        }
      }
      for (auto const& [home, objects] : requests) {
        proxy_[home].send<&ReplayComm::resolveEndpoints>(here, objects);
      }
    });

    runInEpochCollective("ReplayComm -> redistribute edges", [&] {
      std::unordered_map<NodeType, CommMapType> outgoing;
      for (auto const& [key, volume] : recorded) {
        if (is_replica(key)) {
          continue;
        }
        auto edge = key;
        updateEndpoint(edge.from_);
        updateEndpoint(edge.to_);

        // Keep shared data on its recording rank. Only direct object edges
        // need a second copy, and only when the endpoints are on two ranks.
        auto owner = here;
        if (edge.to_.id != no_element_id) {
          owner = edge.to_.curr_node;
        } else if (edge.from_.id != no_element_id) {
          owner = edge.from_.curr_node;
        }
        outgoing[owner].emplace(edge, volume);
        if (
          edge.commCategory() == elm::CommCategory::SendRecv and edge.offNode()
        ) {
          outgoing[edge.from_.curr_node].emplace(edge, volume);
        }
      }
      for (auto const& [node, edges] : outgoing) {
        if (node == here) {
          receiveEdges(edges);
        } else {
          proxy_[node].send<&ReplayComm::receiveEdges>(edges);
        }
      }
    });
  }

  objgroup::proxy::Proxy<ReplayComm> proxy_;
  bool has_comm_ = false;
  Locations locations_;
  CommMapType comm_;
};

} // end anonymous namespace

/*static*/ std::shared_ptr<ProposedReassignment>
WorkloadDataMigrator::makeReplayModel(
  std::shared_ptr<LoadModel> base,
  std::shared_ptr<const Reassignment> reassignment
) {
  auto updated = updateCurrentNodes(reassignment);
  auto model = std::make_shared<ProposedReassignment>(base, updated);
  auto const* symmetric = base->getSymmetricComm();
  if (symmetric and reassignment->global_migration_count == 0) {
    return model;
  }

  auto proxy = theObjGroup()->makeCollective<ReplayComm>("ReplayComm");
  auto graph = proxy.get();
  graph->proxy_ = proxy;
  if (symmetric) {
    graph->redistribute(*model, *symmetric, true);
  } else {
    auto const recorded = base->getComm({-1, PhaseOffset::WHOLE_PHASE});
    graph->redistribute(*model, recorded, false);
  }
  updated->comm_ = std::move(graph->comm_);
  proxy.destroyCollective();
  return model;
}

void replayWorkloads(
  PhaseType initial_phase, PhaseType phases_to_run, PhaseType phase_mod
) {
  // read in object loads from json files
  auto const filename = theConfig()->getLBDataFileIn();
  auto workloads = readInWorkloads(filename);

  // Replay takes over post-LB work, including writing the phase statistics.
  auto stats_cb = vt::theCB()->makeBcast<
    &LBManager::replayStatsHandler
  >(theLBManager()->getProxy());

  replayWorkloads(initial_phase, phases_to_run, phase_mod, workloads, stats_cb);
}

void replayWorkloads(
  PhaseType initial_phase, PhaseType phases_to_run, PhaseType phase_mod,
  std::shared_ptr<LBDataHolder> workloads,
  Callback<std::vector<balance::LoadData>> stats_cb
) {
  using ObjIDType = elm::ElementIDStruct;

  auto const this_rank = theContext()->getNode();

  auto const previous_model = theLBManager()->getLoadModel();
  // Replay advances its own phase cursor. The runtime's base model may also
  // be shared by the previously installed model.
  auto base_load_model = std::make_shared<NaivePersistence>(
    std::make_shared<RawData>()
  );
  base_load_model->setLoads(
    &workloads->node_data_, &workloads->node_comm_,
    &workloads->user_defined_lb_info_
  );
  std::set<ObjIDType> migratable_objects_here;

  // simulate the given number of phases
  auto stop_phase = initial_phase + phases_to_run;
  for (PhaseType phase = initial_phase; phase < stop_phase; phase++) {
    PhaseType input_phase = phase_mod == 0 ? phase : phase % phase_mod;

    // point the load model at the workloads for the relevant phase
    runInEpochCollective("WorkloadReplayDriver -> updateLoads", [=] {
      base_load_model->updateLoads(input_phase);
    });

    if (theConfig()->vt_debug_replay) {
      size_t count = 0;
      for (auto workload_id : *base_load_model) {
        if (workload_id.isMigratable()) {
          ++count;
          vt_debug_print(
            normal, replay,
            "workload for element {} is here on input_phase {}\n", workload_id, input_phase
          );
        }
      }
      vt_debug_print(
        terse, replay,
        "Number of known workloads: {}\n", count
      );
    }

    std::shared_ptr<ProposedReassignment> pre_lb_load_model;
    if (phase == initial_phase) {
      for (auto obj : *base_load_model) {
        if (obj.isMigratable()) {
          migratable_objects_here.insert(obj);
        }
      }
      // Even before the first migration, JSON endpoints carry the file rank.
      auto initial = std::make_shared<Reassignment>();
      initial->node_ = this_rank;
      initial->global_migration_count = 0;
      pre_lb_load_model = WorkloadDataMigrator::makeReplayModel(
        base_load_model, initial
      );
    } else {
      if (this_rank == 0) {
        vt_print(
          replay, "Migrating object workloads to phase {} ranks...\n", phase
        );
      }

      // get the workloads to the ranks where the objects currently exist
      pre_lb_load_model = WorkloadDataMigrator::relocateWorkloadsForReplay(
        base_load_model, migratable_objects_here
      );
    }

    theLBManager()->setLoadModel(
      std::make_shared<ReplayPhase>(pre_lb_load_model)
    );

    if (this_rank == 0) {
      vt_print(replay, "Simulating phase {} using inputs from phase {}...\n", phase, input_phase);
    }

    if (theConfig()->vt_debug_replay) {
      size_t count = 0;
      for (auto workload_id : *pre_lb_load_model) {
        if (workload_id.isMigratable()) {
          ++count;
          vt_debug_print(
            normal, replay,
            "element {} is here on phase {} before LB\n", workload_id, phase
          );
        }
      }
      vt_debug_print(
        terse, replay,
        "Number of objects before LB: {}\n", count
      );
    }

    vt_debug_print(
      terse, replay,
      "constructing load model from real load balancer\n"
    );

    runInEpochCollective("WorkloadReplayDriver -> runRealLB", [&] {
      // run the load balancer but don't let it automatically migrate;
      // instead, remember where the LB wanted to migrate objects

      auto postLBWork = [&](ReassignmentMsg *msg) {
        auto lb_reassignment = msg->reassignment;
        auto proposed_model = WorkloadDataMigrator::makeReplayModel(
          pre_lb_load_model, lb_reassignment
        );
        migratable_objects_here.clear();
        for (auto obj : *proposed_model) {
          if (obj.isMigratable()) {
            migratable_objects_here.insert(obj);
            vt_debug_print(
              normal, replay,
              "element {} is here on phase {} after LB\n", obj, phase
            );
          }
        }
        auto last_phase_info = theLBManager()->getPhaseInfo();
        last_phase_info->migration_count =
          lb_reassignment->global_migration_count;
        last_phase_info->ran_lb = true;
        vt_debug_print(
          terse, replay,
          "Number of objects after LB: {}\n", migratable_objects_here.size()
        );
        runInEpochCollective("postLBWorkForReplay -> computeStats", [=] {
          theLBManager()->setComputingBeforeLBStats(false);
          theLBManager()->computeStatistics(
            proposed_model, false, phase, stats_cb
          );
        });
      };
      auto cb = theCB()->makeFunc<ReassignmentMsg>(
        vt::pipe::LifetimeEnum::Once, postLBWork
      );
      auto lb = theLBManager()->decideLBToRun(phase, true);
      theLBManager()->startLB(phase, lb, cb);
    });
    runInEpochCollective("WorkloadReplayDriver -> destroyLB", [&] {
      theLBManager()->destroyLB();
    });
    thePhase()->printSummary(theLBManager()->getPhaseInfo());
  }

  theLBManager()->setLoadModel(previous_model);
}

std::shared_ptr<LBDataHolder>
readInWorkloads(const std::string &filename) {
  using util::json::Reader;

  Reader r{filename};
  auto json = r.readFile();
  auto sd = std::make_shared<LBDataHolder>(*json);

  for (auto &phase_data : sd->node_data_) {
    vt_debug_print(
      normal, replay,
      "found {} loads for phase {}\n",
      phase_data.second.size(), phase_data.first
    );
  }

  for (auto &phase_data : sd->node_comm_) {
    vt_debug_print(
      normal, replay,
      "found {} comms for phase {}\n",
      phase_data.second.size(), phase_data.first
    );
  }

  return sd;
}


/*static*/
objgroup::proxy::Proxy<WorkloadDataMigrator>
WorkloadDataMigrator::construct(std::shared_ptr<LoadModel> model_base) {
  auto my_proxy = theObjGroup()->makeCollective<WorkloadDataMigrator>(
    "WorkloadDataMigrator"
  );
  auto strat = my_proxy.get();
  auto base_proxy = my_proxy.template castToBase<lb::BaseLB>();
  vt_debug_print(
    verbose, replay,
    "WorkloadDataMigrator proxy={} base_proxy={}\n",
    my_proxy.getProxy(), base_proxy.getProxy()
  );
  strat->proxy_ = base_proxy;
  strat->load_model_ = model_base.get();
  return my_proxy;
}

void WorkloadDataMigrator::runLB(LoadType) { }

void WorkloadDataMigrator::inputParams([[maybe_unused]] ConfigEntry* spec) { }

std::unordered_map<std::string, std::string>
WorkloadDataMigrator::getInputKeysWithHelp() {
  std::unordered_map<std::string, std::string> const keys_help;
  return keys_help;
}

/*static*/
std::shared_ptr<Reassignment>
WorkloadDataMigrator::updateCurrentNodes(
  std::shared_ptr<const Reassignment> lb_reassignment
) {
  auto modified_reassignment = std::make_shared<Reassignment>();
  modified_reassignment->node_ = lb_reassignment->node_;
  modified_reassignment->global_migration_count =
    lb_reassignment->global_migration_count;
  modified_reassignment->comm_ = lb_reassignment->comm_;
  for (auto &dep : lb_reassignment->depart_) {
    ObjIDType id = dep.first;
    NodeType dest = dep.second;
    id.curr_node = dest;
    modified_reassignment->depart_[id] = dest;
  }
  auto const this_rank = vt::theContext()->getNode();
  for (auto &arr : lb_reassignment->arrive_) {
    ObjIDType id = arr.first;
    id.curr_node = this_rank;
    modified_reassignment->arrive_[id] = arr.second;
  }
  return modified_reassignment;
}

/*static*/
std::shared_ptr<ProposedReassignment>
WorkloadDataMigrator::relocateWorkloadsForReplay(
  std::shared_ptr<LoadModel> model_base,
  std::set<ObjIDType> const& migratable_objects_here
) {
  // Object workloads may exist on arbitrary ranks instead of being colocated
  // with the objects themselves. Relocate the workloads to where the objects
  // themselves exist. Do this by first migrating home all workloads that are
  // neither at home nor colocated with the object. Finally, migrate from home
  // all workloads not already colocated with the object.

  std::shared_ptr<ProposedReassignment> move_home_model =
    relocateMisplacedWorkloadsHome(model_base, migratable_objects_here);

  std::shared_ptr<ProposedReassignment> move_here_model =
    relocateMisplacedWorkloadsHere(move_home_model, migratable_objects_here);

  return move_here_model;
}

/*static*/
std::shared_ptr<ProposedReassignment>
WorkloadDataMigrator::relocateMisplacedWorkloadsHome(
  std::shared_ptr<LoadModel> model_base,
  std::set<ObjIDType> const& migratable_objects_here
) {
  std::shared_ptr<ProposedReassignment> move_home_model = nullptr;

  runInEpochCollective("WorkloadDataMigrator -> migrateLBDataHome", [&] {
    auto norm_lb_proxy = WorkloadDataMigrator::construct(model_base);
    auto normalizer = norm_lb_proxy.get();
    move_home_model = normalizer->createModelToMoveWorkloadsHome(
      model_base, migratable_objects_here
    );
    norm_lb_proxy.destroyCollective();
  });

  return move_home_model;
}

/*static*/
std::shared_ptr<ProposedReassignment>
WorkloadDataMigrator::relocateMisplacedWorkloadsHere(
  std::shared_ptr<LoadModel> model_base,
  std::set<ObjIDType> const& migratable_objects_here
) {
  std::shared_ptr<ProposedReassignment> move_here_model = nullptr;

  runInEpochCollective("WorkloadDataMigrator -> migrateLBDataHere", [&] {
    auto norm_lb_proxy = WorkloadDataMigrator::construct(model_base);
    auto normalizer = norm_lb_proxy.get();
    move_here_model = normalizer->createModelToMoveWorkloadsHere(
      model_base, migratable_objects_here
    );
    norm_lb_proxy.destroyCollective();
  });

  return move_here_model;
}

std::shared_ptr<ProposedReassignment>
WorkloadDataMigrator::createModelToMoveWorkloadsHome(
  std::shared_ptr<LoadModel> model_base,
  std::set<ObjIDType> const& migratable_objects_here
) {
  auto const this_rank = vt::theContext()->getNode();
  vt_debug_print(
    terse, replay,
    "constructing load model to get loads from file location to home\n"
  );

  runInEpochCollective("WorkloadDataMigrator -> transferLBDataHome", [&] {
    for (auto workload_id : *model_base) {
      if (workload_id.isMigratable()) {
        // if the object belongs here, do nothing; otherwise, "transfer" it to
        // the home rank so that it can later be sent to the rank holding the
        // object
        if (workload_id.getHomeNode() != this_rank) {
          if (migratable_objects_here.count(workload_id) == 0) {
            vt_debug_print(
              verbose, replay,
              "will transfer load of {} home to {}\n",
              workload_id, workload_id.getHomeNode()
            );
            migrateObjectTo(workload_id, workload_id.getHomeNode());
          }
        }
      }
    }
  });

  auto tmp_assignment = normalizeReassignments();
  return makeReplayModel(model_base, tmp_assignment);
}

std::shared_ptr<ProposedReassignment>
WorkloadDataMigrator::createModelToMoveWorkloadsHere(
  std::shared_ptr<LoadModel> model_base,
  std::set<ObjIDType> const& migratable_objects_here
) {
  auto const this_rank = vt::theContext()->getNode();
  vt_debug_print(
    terse, replay,
    "constructing load model to get loads from home to here\n"
  );

  runInEpochCollective("WorkloadDataMigrator -> transferLBDataHere", [&] {
    // Scan the placement once, even when most workloads are already local.
    auto missing = migratable_objects_here;
    for (auto obj : *model_base) {
      missing.erase(obj);
    }
    for (auto obj : missing) {
      assert(obj.getHomeNode() != this_rank);
      vt_debug_print(
        verbose, replay,
        "will transfer load of {} from home {}\n", obj, obj.getHomeNode()
      );
      // Override curr_node to force retrieval from the home rank.
      obj.curr_node = obj.getHomeNode();
      migrateObjectTo(obj, this_rank);
    }
  });

  auto tmp_assignment = normalizeReassignments();
  return makeReplayModel(model_base, tmp_assignment);
}

}}}}} /* end namespace vt::vrt::collection::balance::replay */
