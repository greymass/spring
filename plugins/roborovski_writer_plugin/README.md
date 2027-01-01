# roborovski_writer_plugin

You add `eosio::roborovski_writer_plugin` to a history node so that nodeos writes the storage [Roborovski](https://roborovski.io) serves a chain's full history from: core storage, the sliced block history, and the ABI cache, the historical ABI record beside it. Roborovski calls this plugin mode.

The plugin buffers each accepted block on disk, writes it to core storage once nodeos makes it irreversible, and publishes it to readers only after it is durable. A restart, a crash or a power loss never changes history a reader has seen.

## Documentation

The operator documentation is at [roborovski.io](https://roborovski.io):

- [Setting Up nodeos](https://roborovski.io/guides/nodeos/): build nodeos with the plugin, configure it, start a store and restart after a failure.
- [Writer Plugin Reference](https://roborovski.io/reference/writer-plugin/): every option, metric, HTTP endpoint and log line.
- [Repairing a Store](https://roborovski.io/operations/repair/): rebuild history that is damaged or differs from the chain.
- [Moving a Store Between Modes](https://roborovski.io/advanced/cutover/): move a store that coreindex writes from trace files to the plugin, and back.

[`examples/config.ini`](examples/config.ini) is a complete configuration for a history node with the plugin.

## Tests

The plugin's tests build with the rest of Spring and run as `ctest -R roborovski_writer`: the unit tests in `test/`, and the fault and recovery tests in `test/integration/`, which the build copies into its `tests` directory beside Spring's own. `tests/roborovski_writer_gates.sh`, run from the build directory, runs every fault and recovery gate once and keeps the logs.

The fault tests set the environment variable `ROBOROVSKI_WRITER_FAULT`. Leave it unset in operation.

## Storage format

[`libraries/coremanifest/FORMAT.md`](https://github.com/greymass/roborovski/blob/master/libraries/coremanifest/FORMAT.md) in `greymass/roborovski` specifies the control files that the plugin and coreindex share.
