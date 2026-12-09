#pragma once

#include <eosio/chain/trace.hpp>
#include <eosio/chain/types.hpp>
#include <eosio/chain/block.hpp>
#include <utility>

namespace eosio { namespace trace_api {

   struct authorization_trace_v0 {
      chain::name account;
      chain::name permission;
   };

   struct action_trace_v0 {
      fc::unsigned_int                  action_ordinal;
      fc::unsigned_int                  creator_action_ordinal;
      fc::unsigned_int                  closest_unnotified_ancestor_action_ordinal;

      /// receipt
        chain::name                     receipt_receiver = {};
        //digest_type                   act_digest;
        uint64_t                        global_sequence = 0; ///< total number of actions dispatched since genesis
        uint64_t                        recv_sequence   = 0; ///< total number of actions with this receiver since genesis
        chain::flat_map<chain::account_name, uint64_t> auth_sequence = {};
        fc::unsigned_int                code_sequence = 0; ///< total number of setcodes
        fc::unsigned_int                abi_sequence  = 0; ///< total number of setabis
      /// receipt

      chain::name                       receiver;

      /// act
        chain::name                     account;
        chain::name                     action;  // name
        std::vector<authorization_trace_v0> authorization;
        chain::bytes                    data;
      /// act

      bool                              context_free = false;
      fc::microseconds                  elapsed;
      //string                          console;
      //transaction_id_type             trx_id; ///< the transaction that generated this action
      //uint32_t                        block_num = 0;
      //block_timestamp_type            block_time;
      //fc::optional<block_id_type>     producer_block_id;
      chain::flat_set<chain::account_delta> account_ram_deltas;
      //fc::optional<fc::exception>     except;
      //fc::optional<uint64_t>          error_code;
   };

   struct action_trace_v1  :  public action_trace_v0  {
      chain::bytes                        return_value = {};
   };

  struct transaction_trace_v0 {
      using status_type = chain::transaction_receipt_header::status_enum;

      chain::transaction_id_type    id = {};
      std::vector<action_trace_v0>  actions = {};
   };

  struct transaction_trace_v1 : public transaction_trace_v0 {
     fc::enum_type<uint8_t,status_type>         status = {};
     uint32_t                                   cpu_usage_us = 0;
     fc::unsigned_int                           net_usage_words;
     std::vector<chain::signature_type>         signatures = {};
     chain::transaction_header                  trx_header = {};
  };

  struct transaction_trace_v2 {
     using status_type = chain::transaction_receipt_header::status_enum;
     chain::transaction_id_type                 id = {};
     std::variant<std::vector<action_trace_v1>> actions = {};
     fc::enum_type<uint8_t,status_type>         status = {};
     uint32_t                                   cpu_usage_us = 0;
     fc::unsigned_int                           net_usage_words;
     std::vector<chain::signature_type>         signatures = {};
     chain::transaction_header                  trx_header = {};
  };

  struct transaction_trace_v3: transaction_trace_v2 {
     uint32_t                                   block_num = {};
     chain::block_timestamp_type                block_time = chain::block_timestamp_type(0);
     std::optional<chain::block_id_type>        producer_block_id = {};
  };

  struct block_trace_v0 {
     chain::block_id_type               id = {};
     uint32_t                           number = {};
     chain::block_id_type               previous_id = {};
     chain::block_timestamp_type        timestamp = chain::block_timestamp_type(0);
     chain::name                        producer = {};
     std::vector<transaction_trace_v0>  transactions = {};
  };

  struct block_trace_v1 : public block_trace_v0 {
     chain::checksum256_type            transaction_mroot = {};
     chain::checksum256_type            action_mroot = {};
     uint32_t                           schedule_version = {};
     std::vector<transaction_trace_v1>  transactions_v1 = {};
  };

  struct block_trace_v2 {
     chain::block_id_type               id = {};
     uint32_t                           number = {};
     chain::block_id_type               previous_id = {};
     chain::block_timestamp_type        timestamp = chain::block_timestamp_type(0);
     chain::name                        producer = {};
     chain::checksum256_type            transaction_mroot = {};
     chain::checksum256_type            action_mroot = {};
     uint32_t                           schedule_version = {};
     std::variant<std::vector<transaction_trace_v2>, std::vector<transaction_trace_v3>>  transactions = {};
  };

  struct cache_trace {
      chain::transaction_trace_ptr        trace;
      chain::packed_transaction_ptr       trx;
  };

  struct block_trxs_entry {
      std::vector<chain::transaction_id_type> ids;
      uint32_t                                block_num = 0;
  };

} }

FC_REFLECT(eosio::trace_api::authorization_trace_v0, (account)(permission))
FC_REFLECT(eosio::trace_api::action_trace_v0, (action_ordinal)(creator_action_ordinal)(closest_unnotified_ancestor_action_ordinal)(receipt_receiver)(global_sequence)(recv_sequence)(auth_sequence)(code_sequence)(abi_sequence)(receiver)(account)(action)(authorization)(data)(context_free)(elapsed)(account_ram_deltas))
FC_REFLECT_DERIVED(eosio::trace_api::action_trace_v1, (eosio::trace_api::action_trace_v0),(return_value))
FC_REFLECT(eosio::trace_api::transaction_trace_v0, (id)(actions))
FC_REFLECT_DERIVED(eosio::trace_api::transaction_trace_v1, (eosio::trace_api::transaction_trace_v0), (status)(cpu_usage_us)(net_usage_words)(signatures)(trx_header))
FC_REFLECT(eosio::trace_api::transaction_trace_v2, (id)(actions)(status)(cpu_usage_us)(net_usage_words)(signatures)(trx_header))
FC_REFLECT_DERIVED(eosio::trace_api::transaction_trace_v3, (eosio::trace_api::transaction_trace_v2), (block_num)(block_time)(producer_block_id))
FC_REFLECT(eosio::trace_api::block_trace_v0, (id)(number)(previous_id)(timestamp)(producer)(transactions))
FC_REFLECT_DERIVED(eosio::trace_api::block_trace_v1, (eosio::trace_api::block_trace_v0), (transaction_mroot)(action_mroot)(schedule_version)(transactions_v1))
FC_REFLECT(eosio::trace_api::block_trace_v2, (id)(number)(previous_id)(timestamp)(producer)(transaction_mroot)(action_mroot)(schedule_version)(transactions))
FC_REFLECT(eosio::trace_api::cache_trace, (trace)(trx))
FC_REFLECT(eosio::trace_api::block_trxs_entry, (ids)(block_num))
