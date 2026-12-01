project(
  'ami-host-if-accounts',
  'cpp',
  version: '1.0',
  # libipmid's headers are C++23 (sdbusplus/asio/connection.hpp uses
  # std::move_only_function), so this has to match phosphor-ipmi-host.
  default_options: [
    'cpp_std=c++23',
    'warning_level=3',
  ],
)

ipmid_dep = dependency('libipmid')
phosphor_logging_dep = dependency('phosphor-logging')
sdbusplus_dep = dependency('sdbusplus')
openssl_dep = dependency('openssl')
nlohmann_json_dep = dependency('nlohmann_json')
boost_dep = dependency('boost', modules: ['context', 'coroutine'])

shared_module(
  'ami-host-if-accounts',
  'main.cpp',
  implicit_include_directories: false,
  dependencies: [
    ipmid_dep,
    phosphor_logging_dep,
    sdbusplus_dep,
    openssl_dep,
    nlohmann_json_dep,
    boost_dep,
  ],
  install: true,
  install_dir: get_option('libdir') / 'ipmid-providers',
)
