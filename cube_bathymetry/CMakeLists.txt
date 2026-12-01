cmake_minimum_required(VERSION 3.14.4)
project(cube_bathymetry)

# This package carries the compute-heavy CUBE estimator + the offline importers
# (import_bag / bag_to_geotiff). colcon supplies no CMAKE_BUILD_TYPE by default,
# which builds at -O0 and makes import_bag ~10-50x slower (an hours-long offline
# import instead of minutes). Default to an optimized build when the workspace
# didn't pick one (cube_bathymetry#63).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Default optimized build" FORCE)
  message(STATUS "cube_bathymetry: defaulting CMAKE_BUILD_TYPE to RelWithDebInfo")
endif()

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif()
if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(ament_cmake REQUIRED)
find_package(ZLIB REQUIRED)  # import_bag --tile-size-report (#112)
find_package(Eigen3 REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(grid_map_core REQUIRED)
find_package(grid_map_ros REQUIRED)
find_package(tf2_eigen REQUIRED)
find_package(lifecycle_msgs)
find_package(marine_acoustic_msgs REQUIRED)
find_package(nav_msgs REQUIRED)  # odometry for speed-over-ground
find_package(marine_autonomy REQUIRED)
find_package(marine_backscatter REQUIRED)  # seabed normal and incidence angle (#173)
find_package(marine_bathymetry_store REQUIRED)  # store epoch import (#57)
find_package(marine_interfaces REQUIRED)  # SonarVisualizationTile transport (#230)
find_package(marine_tiled_raster_store REQUIRED)  # TileCatalogBuilder (#230)
find_package(marine_mbes_backscatter_store REQUIRED)  # backscatter store layer (#80)
find_package(marine_survey_index REQUIRED)  # dirty-tile query for incremental regen (#111)
find_package(SQLite3 REQUIRED)  # survey_index.db handle (#111)
find_package(rclcpp REQUIRED)
find_package(rclcpp_lifecycle REQUIRED)
find_package(rosbag2_cpp REQUIRED)
find_package(rosbag2_transport REQUIRED)
find_package(sensor_msgs REQUIRED)
find_package(std_srvs REQUIRED)  # ~/reset Trigger service (#167)
find_package(tf2 REQUIRED)
find_package(tf2_geometry_msgs REQUIRED)
find_package(tf2_ros REQUIRED)
find_package(tf2_sensor_msgs REQUIRED)

find_package(GDAL CONFIG REQUIRED)
find_package(nlohmann_json REQUIRED)  # level plan JSON (#143)
find_package(OpenSSL REQUIRED)  # build fingerprint: SHA-256 of the backscatter curve/table (#172)

add_library(cube_bathymetry
  src/angular_response_curve.cpp
  src/backscatter_table.cpp   # per-pulse-mode table + mode-key spec (#172)
  src/backscatter_mode.cpp    # per-ping mode resolver (#172)
  src/detections_projector.cpp
  src/error_model.cpp
  src/gain_declaration.cpp    # operator-declared sonar gain states (#176)
  src/geo_grid.cpp
  src/geo_map_sheet.cpp
  src/grid.cpp
  src/hypothesis.cpp
  src/map_sheet.cpp
  src/node.cpp
  src/parameters.cpp
  src/ping_georeference.cpp   # earth-frame georeferencing of one projected ping (#173)
)

target_include_directories(cube_bathymetry PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)

target_link_libraries(cube_bathymetry
  ${marine_acoustic_msgs_TARGETS}
  marine_autonomy::marine_autonomy
  # DetectionsProjector needs tf2::BufferCore::lookupTransform + tf2::getEulerYPR
  # (tf2::tf2, the minimal core target -- no rclcpp in its own interface) and
  # tf2::fromMsg(Quaternion) used by getEulerYPR (tf2_geometry_msgs, header-only).
  # The projection *headers/sources* are rclcpp-free, which is what makes the
  # projector unit-testable and reusable offline with only a tf2::BufferCore.
  # Note: the cube_bathymetry .so still links rclcpp transitively (via
  # marine_autonomy, and via tf2_geometry_msgs -> tf2_ros); this is unchanged by
  # the projector and is not a new link-level dependency.
  tf2::tf2
  tf2_geometry_msgs::tf2_geometry_msgs
)

install(TARGETS cube_bathymetry EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

install(DIRECTORY include/ DESTINATION include/${PROJECT_NAME})

# Depth-adaptive level planning (#143): the sounding count grid + Calder's
# level-of-aggregation query, the level plan, and the build fingerprint. Pure
# (no ROS, no CUBE estimator) so the plan can be computed, inspected and reused
# without the estimator; its own target so the tiled-raster-store dependency
# stays scoped to the offline tools that plan.
add_library(cube_bathymetry_level_plan
  src/count_grid.cpp
  src/level_plan.cpp
  src/build_fingerprint.cpp   # ADR-0003 schema v3: tiling (#143), backscatter_correction (#172), gain_declaration (#176)
  src/recon.cpp               # recon pass: counts + decision depths + sounding spill
)
target_include_directories(cube_bathymetry_level_plan PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(cube_bathymetry_level_plan
  cube_bathymetry                    # GeoSounding + Parameters::maxSpreadRadius (recon)
  marine_autonomy::marine_autonomy   # gggs (Level, GridIndex, CellIndex, parent)
  marine_tiled_raster_store::marine_tiled_raster_store  # count-tile GeoTIFF io
  marine_bathymetry_store::marine_bathymetry_store  # depthAdaptiveLevel (uma#369)
  nlohmann_json::nlohmann_json
  OpenSSL::Crypto                    # sha256File / sha256Text (#172)
)
install(TARGETS cube_bathymetry_level_plan EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# GeoGrid -> bathymetry-store-tile conversion (#57, #21). Kept in its OWN target
# so the store dependency does NOT leak into the core cube_bathymetry library
# (and thus not into detections_to_pointcloud, which has no need for the data
# store). Linked by the offline import_bag tool and its test, AND -- since the
# draft-tile persistence work (#21) -- by the runtime cube_bathymetry_node, which
# uses geoGridToTile / loadIntoSheet to save and warm-start draft tiles.
add_library(cube_bathymetry_store_import
  src/store_import.cpp
  src/batch_regen.cpp   # exact scatter/gather store rebuild (#96)
  src/multi_level_accumulator.cpp   # one accumulator per plan level (#143)
)
target_link_libraries(cube_bathymetry_store_import
  cube_bathymetry
  cube_bathymetry_level_plan  # LevelPlan drives the multi-level accumulator (#143)
  marine_bathymetry_store::marine_bathymetry_store
  marine_mbes_backscatter_store::marine_mbes_backscatter_store  # MbesCell (#80)
)
install(TARGETS cube_bathymetry_store_import EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# Survey-index dirty-tile query for incremental regen (#111, ADR-0002). Its OWN
# target so the marine_survey_index + SQLite3 dependency stays scoped to the
# batch_regen tool + its test and does NOT leak into the core cube_bathymetry
# library. The DB itself is a runtime SOFT dependency: batch_regen falls back to
# full regen when survey_index.db is absent (the package is a build dep, the file
# is not required at runtime).
add_library(cube_bathymetry_survey_index_query src/survey_index_query.cpp)
target_include_directories(cube_bathymetry_survey_index_query PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(cube_bathymetry_survey_index_query
  cube_bathymetry_level_plan         # LevelPlan-aware dirtyTiles (#143)
  marine_autonomy::marine_autonomy   # gggs (GridIndex, Level, parent, levels)
  marine_survey_index::marine_survey_index_core  # PassRow, queryPasses, tilesForBoundingBox
  SQLite::SQLite3
)
install(TARGETS cube_bathymetry_survey_index_query EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)


# Incidence angle against the local seabed normal (#173). Its own target so the
# marine_backscatter dependency (the shared seabed-geometry module, plus the
# store reader behind BathyDem) stays out of the core cube_bathymetry library
# and the live node.
add_library(cube_bathymetry_slope_incidence src/slope_incidence.cpp)
target_include_directories(cube_bathymetry_slope_incidence PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(cube_bathymetry_slope_incidence
  cube_bathymetry
  marine_backscatter::marine_backscatter
)
install(TARGETS cube_bathymetry_slope_incidence EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# The record of what a slope-corrected backscatter store was derived from, and
# its crash-safe publish (#173). Its own target: it needs the SHA-256 of the
# level-plan library and the JSON library, and nothing of the estimator.
add_library(cube_bathymetry_derived_tiles
  src/derived_tiles.cpp
  src/beam_ledger.cpp   # per-beam incidence ledger of a slope run (#173)
)
target_include_directories(cube_bathymetry_derived_tiles PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(cube_bathymetry_derived_tiles
  cube_bathymetry_level_plan         # sha256File / sha256Text
  marine_autonomy::marine_autonomy   # gggs tile geometry
  nlohmann_json::nlohmann_json
)
install(TARGETS cube_bathymetry_derived_tiles EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# The slope run of import_bag (#173): request validation, the store lock and
# recovery, the surface, the scratch directory, contributor attribution and the
# publish. Its own target so the marine_backscatter dependency stays scoped to
# the offline tool and its test.
add_library(cube_bathymetry_slope_run src/slope_run.cpp)
target_include_directories(cube_bathymetry_slope_run PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_link_libraries(cube_bathymetry_slope_run
  cube_bathymetry
  cube_bathymetry_slope_incidence
  cube_bathymetry_derived_tiles
  marine_backscatter::marine_backscatter
  marine_mbes_backscatter_store::marine_mbes_backscatter_store
)
install(TARGETS cube_bathymetry_slope_run EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# GeoMapSheet -> map-frame grid_map projection (#21). In its own target so the
# live publish path is unit-testable (publish-equivalence regression test) with
# only grid_map_core -- no ROS node, no message conversion.
add_library(cube_bathymetry_grid_projection src/grid_projection.cpp)
target_link_libraries(cube_bathymetry_grid_projection
  cube_bathymetry
)
# grid_map_core ships an Eigen-plugin header that must be on the include path and
# its -DEIGEN_*_PLUGIN definitions in scope. The definitions come from the
# package's grid_map_core-extras.cmake, added at directory scope by find_package;
# the exported target carries the include path (and the library).
target_link_libraries(cube_bathymetry_grid_projection grid_map_core::grid_map_core)
install(TARGETS cube_bathymetry_grid_projection EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# GeoGrid -> quantized SonarVisualizationTile (#78, ADR-0008). Own target so the
# marine_interfaces message dependency stays out of the core cube_bathymetry
# library (mirrors grid_projection's isolation) and the quantization is
# unit-testable without a ROS node.
add_library(cube_bathymetry_quantize_tile src/quantize_tile.cpp)
target_link_libraries(cube_bathymetry_quantize_tile
  cube_bathymetry
  ${marine_interfaces_TARGETS}
)
install(TARGETS cube_bathymetry_quantize_tile EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# SonarInfo -> AngularResponseCurve validation (#102). Own target so the
# marine_interfaces message dependency stays out of the core cube_bathymetry
# library (mirrors quantize_tile's isolation) and the accept/reject logic is
# unit-testable without a ROS node.
add_library(cube_bathymetry_sonar_info_curve src/sonar_info_curve.cpp)
target_link_libraries(cube_bathymetry_sonar_info_curve
  cube_bathymetry
  ${marine_interfaces_TARGETS}
)
install(TARGETS cube_bathymetry_sonar_info_curve EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# Soundings drop/lag accounting for the live node's periodic log. Own target with
# no ROS dependency, so the gap detection, ages and rates are unit-testable
# without a middleware.
add_library(cube_bathymetry_ingest_stats src/ingest_stats.cpp)
target_link_libraries(cube_bathymetry_ingest_stats
  cube_bathymetry
)
install(TARGETS cube_bathymetry_ingest_stats EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# Forward constant-gradient SSP ray tracer (#126). Own target with NO
# dependencies beyond the standard library — shared forward model for the
# unh_marine_autonomy#300 phase-2 inversion and marine_perception_tools#28,
# which link this target alone (link-level isolation; the package's exported
# dependency set still resolves for any find_package(cube_bathymetry)).
add_library(cube_bathymetry_ssp_ray_tracer src/ssp_ray_tracer.cpp)
target_include_directories(cube_bathymetry_ssp_ray_tracer PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  # Headers install to include/${PROJECT_NAME}/ (see the install(DIRECTORY
  # include/ ...) above), so `#include "cube_bathymetry/ssp_ray_tracer.h"`
  # only resolves with include/${PROJECT_NAME} on the search path -- a bare
  # `include` here leaves a target-only consumer unable to find the header.
  $<INSTALL_INTERFACE:include/${PROJECT_NAME}>
)
# The two named consumers (unh_marine_autonomy#300, marine_perception_tools#28)
# link this into shared libraries and a Python extension module, which cannot
# absorb a non-PIC static archive.
set_target_properties(cube_bathymetry_ssp_ray_tracer PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)
# The implementation uses libm (sin/asin/log/expm1). g++ links it implicitly,
# but a consumer driving the link with gcc (e.g. a C host program or some
# Python-extension toolchains) does not — propagate it on the interface so
# the exported target is self-sufficient (round-2 review finding).
target_link_libraries(cube_bathymetry_ssp_ray_tracer PUBLIC m)
install(TARGETS cube_bathymetry_ssp_ray_tracer EXPORT export_${PROJECT_NAME}
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
)

# The node's compile/link requirements live on an INTERFACE target so the
# executable and test_node_lifecycle consume ONE list and cannot drift (#164).
# The node class is src/cube_bathymetry_node.hpp -- deliberately not under
# include/, so it is neither installed nor public API; consumers add src/ to
# their own private include path.
add_library(cube_bathymetry_node_link INTERFACE)
target_include_directories(cube_bathymetry_node_link INTERFACE
  ${grid_map_ros_INCLUDE_DIRS}
)
target_link_libraries(cube_bathymetry_node_link INTERFACE
  cube_bathymetry
  cube_bathymetry_grid_projection
  cube_bathymetry_quantize_tile   # GeoGrid -> SonarVisualizationTile (#78)
  cube_bathymetry_sonar_info_curve  # SonarInfo curve delivery (#102)
  cube_bathymetry_ingest_stats  # soundings drop/lag log
  cube_bathymetry_store_import   # geoGridToTile / loadIntoSheet + store (#21)
  marine_bathymetry_store::marine_bathymetry_store  # saveTile / load / store API
  marine_tiled_raster_store::marine_tiled_raster_store  # TileCatalogBuilder (#230)
  ${marine_interfaces_TARGETS}  # SonarVisualizationTile / TileCatalog / TileRequest
  ${geometry_msgs_TARGETS}
  ${grid_map_ros_LIBRARIES}
  rclcpp::rclcpp
  rclcpp_lifecycle::rclcpp_lifecycle
  ${sensor_msgs_TARGETS}
  ${std_srvs_TARGETS}  # ~/reset (#167)
  tf2_eigen::tf2_eigen
  tf2_geometry_msgs::tf2_geometry_msgs
  tf2_sensor_msgs::tf2_sensor_msgs
)

add_executable(cube_bathymetry_node src/cube_bathymetry_node.cpp)
target_include_directories(cube_bathymetry_node PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(cube_bathymetry_node cube_bathymetry_node_link)

install(TARGETS cube_bathymetry_node
  DESTINATION lib/${PROJECT_NAME}
)

install(DIRECTORY launch DESTINATION share/${PROJECT_NAME})

# Offline empirical angular-response curve derivation tool (cube#81). Reads a
# SonarDetections bag, bins intensities by |rx_angles|, writes the curve CSV the
# Empirical backscatter correction consumes.
install(PROGRAMS
  scripts/derive_angular_response.py
  scripts/make_bag_excerpt.py
  DESTINATION lib/${PROJECT_NAME}
)

# Operator tool: start a fresh CUBE sheet without restarting the nodes (#164).
install(PROGRAMS
  scripts/reset_cube_nodes.sh
  DESTINATION lib/${PROJECT_NAME}
)

add_executable(detections_to_pointcloud src/detections_to_pointcloud.cpp)

target_link_libraries(detections_to_pointcloud
  cube_bathymetry
  ${geometry_msgs_TARGETS}
  ${marine_acoustic_msgs_TARGETS}
  ${nav_msgs_TARGETS}
  rclcpp::rclcpp
  rclcpp_lifecycle::rclcpp_lifecycle
  ${sensor_msgs_TARGETS}
  tf2_ros::tf2_ros
)

install(TARGETS detections_to_pointcloud
  DESTINATION lib/${PROJECT_NAME}
)

add_executable(bag_to_geotiff src/bag_to_geotiff.cpp)

target_include_directories(bag_to_geotiff PUBLIC
  ${grid_map_ros_INCLUDE_DIRS}
)

target_link_libraries(bag_to_geotiff
  cube_bathymetry
  GDAL::GDAL
  ${geometry_msgs_TARGETS}
  rclcpp::rclcpp
  rosbag2_cpp::rosbag2_cpp
  rosbag2_transport::rosbag2_transport
  ${sensor_msgs_TARGETS}
  tf2_ros::tf2_ros
  # bag_to_geotiff.cpp includes tf2_sensor_msgs/tf2_sensor_msgs.hpp, which
  # includes Eigen; the package's target carries that include path.
  tf2_sensor_msgs::tf2_sensor_msgs
)

install(TARGETS bag_to_geotiff
  DESTINATION lib/${PROJECT_NAME}
)

# Offline detections-bag -> CUBE GeoMapSheet -> bathymetry-store epoch importer (#57).
add_executable(import_bag src/import_bag_main.cpp)
target_link_libraries(import_bag
  cube_bathymetry_derived_tiles  # refuse a slope-run backscatter store (#173)
  cube_bathymetry_slope_run      # --backscatter-angle-basis incidence (#173)
  cube_bathymetry_quantize_tile  # --tile-size-report coverage sizing (#112)
  cube_bathymetry_sonar_info_curve  # SonarInfo curve pre-pass (#102)
  cube_bathymetry_store_import   # brings in cube_bathymetry + marine_bathymetry_store
  marine_mbes_backscatter_store::marine_mbes_backscatter_store  # --bs-store output (#80)
  ${geometry_msgs_TARGETS}
  ${marine_acoustic_msgs_TARGETS}
  ${nav_msgs_TARGETS}
  rclcpp::rclcpp
  rosbag2_cpp::rosbag2_cpp
  rosbag2_transport::rosbag2_transport
  tf2_geometry_msgs::tf2_geometry_msgs
  tf2_ros::tf2_ros
  ZLIB::ZLIB  # --tile-size-report: the same compression udp_bridge applies
)

install(TARGETS import_bag
  DESTINATION lib/${PROJECT_NAME}
)

# Exact, bounded-RAM store rebuild: scatter soundings to per-tile buckets, gather
# each tile in one unbounded pass (no eviction -> bit-exact output) (#96).
add_executable(batch_regen_bag src/batch_regen_main.cpp)
target_link_libraries(batch_regen_bag
  cube_bathymetry_derived_tiles  # refuse a slope-run backscatter store (#173)
  cube_bathymetry_store_import   # BatchRegen + cube_bathymetry + marine_bathymetry_store
  cube_bathymetry_survey_index_query  # --index-db dirty-tile query (#111)
  marine_mbes_backscatter_store::marine_mbes_backscatter_store  # --bs-store output (#80)
  ${geometry_msgs_TARGETS}
  ${marine_acoustic_msgs_TARGETS}
  ${nav_msgs_TARGETS}
  rclcpp::rclcpp
  rosbag2_cpp::rosbag2_cpp
  rosbag2_transport::rosbag2_transport
  tf2_geometry_msgs::tf2_geometry_msgs
  tf2_ros::tf2_ros
)

install(TARGETS batch_regen_bag
  DESTINATION lib/${PROJECT_NAME}
)

if(BUILD_TESTING)
  find_package(ament_lint_auto REQUIRED)
  ament_lint_auto_find_test_dependencies()

  find_package(ament_cmake_gtest REQUIRED)

  # Lifecycle cycle of the live node (#164): second configure must succeed and
  # an unpersisted reconfigure starts empty. Links the same INTERFACE target as
  # the executable. Its own ROS_DOMAIN_ID and localhost-only discovery keep it
  # from talking to live boats, parallel colcon tests or a CI container's other
  # tests (jazzy: ROS_AUTOMATIC_DISCOVERY_RANGE replaces ROS_LOCALHOST_ONLY).
  # The domain id must be <= 101: above it the DDS port formula (7400 + 250 * id)
  # overlaps the ephemeral port range on Linux. Other tests in this workspace use 89
  # (mru_transform) and 101 (marine_web_view); 87 is not taken.
  # Private domain, localhost-only discovery, and any discovery-server / static-peer
  # setting inherited from the environment blanked (as in the mru_transform test).
  set(CUBE_ISOLATED_TEST_ENV
    "ROS_DOMAIN_ID=87;ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST"
    "ROS_DISCOVERY_SERVER=;ROS_STATIC_PEERS=;FASTRTPS_DEFAULT_PROFILES_FILE=;CYCLONEDDS_URI=")
  ament_add_gtest(test_node_lifecycle test/test_node_lifecycle.cpp TIMEOUT 120)
  target_include_directories(test_node_lifecycle PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  # Per-mode table fixture (#172): the live node loads it from backscatter_curve_file.
  target_compile_definitions(test_node_lifecycle PRIVATE
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv"
    GAIN_DECLARATION_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/gain_declaration_v1.csv")
  target_link_libraries(test_node_lifecycle cube_bathymetry_node_link)
  set_tests_properties(test_node_lifecycle PROPERTIES
    ENVIRONMENT "${CUBE_ISOLATED_TEST_ENV}")

  # The `grid` window: window_frame (a fixed window for a multi-vessel node) and
  # grid_publish_interval. Drives the node through its ping callback and a real
  # `grid` subscriber, so it shares the lifecycle test's isolated DDS environment.
  ament_add_gtest(test_grid_window test/test_grid_window.cpp TIMEOUT 120)
  target_include_directories(test_grid_window PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_grid_window cube_bathymetry_node_link)
  set_tests_properties(test_grid_window PROPERTIES
    ENVIRONMENT "${CUBE_ISOLATED_TEST_ENV}")

  # reset_cube_nodes.sh against a stub `ros2` on PATH (#164, #167), 21 case groups:
  # consumer ordering, refusal on a non-empty draft_dir, fail-fast, preflight,
  # flag parsing, the never-configured probe, timeouts, stderr noise,
  # `timeout --foreground` / SIGHUP / SIGPIPE, probe-failure reporting, each
  # node named once, the bounded retry of reads (never of transitions), and the
  # service path: an all-service fleet and its call count, a refusal stopping at
  # the first node, the walk for nodes without a service and a mixed fleet,
  # --allow-persistence, a consumer falling back to the walk, an indeterminate
  # `service list` and a timed-out `service call` (retried, never the walk), every
  # refusing check running before the first service call, and the inactive case.
  # The stub never talks to DDS; the environment is blanked anyway so a future case
  # that does cannot reach live boats (same variables as the mru_transform test).
  add_test(NAME test_reset_cube_nodes
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test/test_reset_cube_nodes.sh
      ${CMAKE_CURRENT_SOURCE_DIR}/scripts/reset_cube_nodes.sh)
  set_tests_properties(test_reset_cube_nodes PROPERTIES
    ENVIRONMENT "${CUBE_ISOLATED_TEST_ENV}")

  ament_add_gtest(test_hypothesis test/test_hypothesis.cpp)
  target_link_libraries(test_hypothesis cube_bathymetry)

  ament_add_gtest(test_node test/test_node.cpp)
  target_link_libraries(test_node cube_bathymetry)
  target_compile_definitions(test_node PRIVATE
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv")

  # Gain-state declaration loader + the shared vectors (#176): the C++ loader
  # and derive_angular_response.py must agree on every case in
  # gain_declaration_vectors.json (canonical form, digest, bad files).
  ament_add_gtest(test_gain_declaration test/test_gain_declaration.cpp)
  target_link_libraries(test_gain_declaration
    cube_bathymetry cube_bathymetry_level_plan nlohmann_json::nlohmann_json)
  target_compile_definitions(test_gain_declaration PRIVATE
    GAIN_DECLARATION_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/gain_declaration_v1.csv"
    GAIN_DECLARATION_VECTORS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/gain_declaration_vectors.json")

  # The resolver that applies a declaration ping by ping, its report and the
  # intensity shift (#176).
  ament_add_gtest(test_gain_state_resolver test/test_gain_state_resolver.cpp)
  target_link_libraries(test_gain_state_resolver cube_bathymetry)

  # Which angle the angular-response correction is indexed by (#173).
  ament_add_gtest(test_incidence_basis test/test_incidence_basis.cpp)
  target_link_libraries(test_incidence_basis cube_bathymetry)

  ament_add_gtest(test_angular_response_curve test/test_angular_response_curve.cpp)
  target_link_libraries(test_angular_response_curve cube_bathymetry)

  # Per-mode table loader + the shared mode-key vectors (#172): the C++ key
  # must match derive_angular_response.py's on every case in mode_keys.json.
  ament_add_gtest(test_backscatter_mode test/test_backscatter_mode.cpp)
  target_link_libraries(test_backscatter_mode cube_bathymetry)
  target_compile_definitions(test_backscatter_mode PRIVATE
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv")

  ament_add_gtest(test_backscatter_table test/test_backscatter_table.cpp)
  target_link_libraries(test_backscatter_table cube_bathymetry nlohmann_json::nlohmann_json)
  target_compile_definitions(test_backscatter_table PRIVATE
    MODE_KEYS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/mode_keys.json"
    DERIVED_CURVE_GOLDEN_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/derived_curve_tier2_seawater.csv"
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv")
  # Golden curve written by derive_angular_response.py (#170): the Python test
  # checks the script still writes it, this test checks the C++ loader reads it.
  # Per-mode table fixture (#172), written by the same Python test: the current
  # single-curve loader must read it as an EMPTY curve, never as garbage rows.
  target_compile_definitions(test_angular_response_curve PRIVATE
    DERIVED_CURVE_GOLDEN_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/derived_curve_tier2_seawater.csv"
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv")

  # derive_angular_response.py (#170): Francois-Garrison absorption, argument
  # validation, header provenance, freshwater byte-identity with the pre-#170
  # tool, ECEF -> geodetic, and an end-to-end --box run over a synthetic bag
  # (rosbag2 + tf2). Writes only under pytest's tmp_path; no DDS traffic, but
  # the isolated environment is applied like the other tests that import rclpy.
  find_package(ament_cmake_pytest REQUIRED)
  # TIMEOUT 300: the --by-mode synthetic streams (#172) take ~25 s in all on the
  # reference workstation; the 120 s it had left too little headroom on a
  # loaded or slower machine.
  ament_add_pytest_test(test_derive_angular_response
    test/test_derive_angular_response.py
    TIMEOUT 300
    ENV ${CUBE_ISOLATED_TEST_ENV})

  # import_bag over a synthetic two-mode bag (PR #175 review): the main-pass
  # SonarInfo association, the table correction and the fingerprint, on the
  # fixed path and the depth-adaptive (recon spill + replay) path. The built
  # binary is handed over in IMPORT_BAG_EXE; without it the test skips.
  ament_add_pytest_test(test_import_bag_mode_table
    test/test_import_bag_mode_table.py
    TIMEOUT 600
    ENV ${CUBE_ISOLATED_TEST_ENV} "IMPORT_BAG_EXE=${CMAKE_CURRENT_BINARY_DIR}/import_bag")

  # batch_regen_bag and the gain-state declaration (#176): the same shift as
  # import_bag, bit-exact parity on the paths they share, and the curve/
  # declaration consistency refusals. Needs both built binaries.
  ament_add_pytest_test(test_batch_regen_gain
    test/test_batch_regen_gain.py
    TIMEOUT 600
    ENV ${CUBE_ISOLATED_TEST_ENV}
      "IMPORT_BAG_EXE=${CMAKE_CURRENT_BINARY_DIR}/import_bag"
      "BATCH_REGEN_EXE=${CMAKE_CURRENT_BINARY_DIR}/batch_regen_bag")

  # The slope run of import_bag over synthetic plane bags (#173): the correction
  # against the aspect, the manifest, the refusals, eviction, publish gating.
  ament_add_pytest_test(test_import_bag_slope
    test/test_import_bag_slope.py
    TIMEOUT 900
    ENV ${CUBE_ISOLATED_TEST_ENV}
      "IMPORT_BAG_EXE=${CMAKE_CURRENT_BINARY_DIR}/import_bag"
      "BATCH_REGEN_EXE=${CMAKE_CURRENT_BINARY_DIR}/batch_regen_bag")

  ament_add_gtest(test_sonar_info_curve test/test_sonar_info_curve.cpp)
  target_link_libraries(test_sonar_info_curve cube_bathymetry_sonar_info_curve)

  # Links ONLY the ray-tracer target — proves the no-dependency isolation.
  ament_add_gtest(test_ssp_ray_tracer test/test_ssp_ray_tracer.cpp)
  target_link_libraries(test_ssp_ray_tracer cube_bathymetry_ssp_ray_tracer)

  ament_add_gtest(test_parameters test/test_parameters.cpp)
  target_link_libraries(test_parameters cube_bathymetry)

  ament_add_gtest(test_grid test/test_grid.cpp)
  target_link_libraries(test_grid cube_bathymetry)

  ament_add_gtest(test_map_sheet test/test_map_sheet.cpp)
  target_link_libraries(test_map_sheet cube_bathymetry)

  ament_add_gtest(test_geo_map_sheet test/test_geo_map_sheet.cpp)
  target_link_libraries(test_geo_map_sheet cube_bathymetry)

  ament_add_gtest(test_error_model test/test_error_model.cpp)
  target_link_libraries(test_error_model cube_bathymetry)

  ament_add_gtest(test_geo_grid test/test_geo_grid.cpp)
  target_link_libraries(test_geo_grid cube_bathymetry)

  ament_add_gtest(test_quantize_tile test/test_quantize_tile.cpp)
  target_link_libraries(test_quantize_tile cube_bathymetry_quantize_tile)

  # Header-only policy (#112); links the core lib for gggs::GridIndex only.
  ament_add_gtest(test_coverage_refresh test/test_coverage_refresh.cpp)
  target_link_libraries(test_coverage_refresh cube_bathymetry)

  # Incidence angle against the seabed normal: known-answer planes, the
  # fallback counts, the baseline, the aspect-independence of the corrected
  # level, and a measurement of the sampler cost over a real-sized store (#173).
  ament_add_gtest(test_slope_incidence test/test_slope_incidence.cpp TIMEOUT 300)
  target_link_libraries(test_slope_incidence
    cube_bathymetry_slope_incidence
    marine_bathymetry_store::marine_bathymetry_store
  )

  # The slope-run store record, its strict loader, bag identity, depth-tile
  # selection, the lock, and publish/recovery with an injected failure (#173).
  ament_add_gtest(test_derived_tiles test/test_derived_tiles.cpp)
  target_link_libraries(test_derived_tiles cube_bathymetry_derived_tiles)

  # The slope run's bookkeeping without bags: request rules, early refusals,
  # contributor attribution, publish (#173).
  ament_add_gtest(test_slope_run test/test_slope_run.cpp TIMEOUT 300)
  target_link_libraries(test_slope_run
    cube_bathymetry_slope_run
    marine_bathymetry_store::marine_bathymetry_store
  )

  # The beam ledger file: round trip, golden bytes shared with the Python reader (#173).
  ament_add_gtest(test_beam_ledger test/test_beam_ledger.cpp)
  target_link_libraries(test_beam_ledger cube_bathymetry_derived_tiles)
  target_compile_definitions(test_beam_ledger PRIVATE
    BEAM_LEDGER_GOLDEN_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/beam_ledger_v1.bin")

  ament_add_gtest(test_ingest_stats test/test_ingest_stats.cpp)
  target_link_libraries(test_ingest_stats cube_bathymetry_ingest_stats)

  # The grid publish split (publish_thread): CoalescingWorker, snapshot projection
  # equal to the pre-split projection, an ingest-while-publishing stress case (the
  # data-race check under -fsanitize=thread) and step timings. No DDS traffic.
  ament_add_gtest(test_publish_worker test/test_publish_worker.cpp TIMEOUT 300)
  target_link_libraries(test_publish_worker cube_bathymetry_node_link)

  ament_add_gtest(test_detections_projector test/test_detections_projector.cpp)
  target_link_libraries(test_detections_projector cube_bathymetry)

  # Sign of rx_angle and the earth-frame beam vector of a georeferenced ping (#173).
  ament_add_gtest(test_beam_geometry test/test_beam_geometry.cpp)
  target_link_libraries(test_beam_geometry cube_bathymetry)

  # Run-summary text for the three offline tools (#144): header-only, so the
  # test needs the include dir and nothing else.
  ament_add_gtest(test_projection_summary test/test_projection_summary.cpp)
  target_include_directories(test_projection_summary PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

  ament_add_gtest(test_store_import test/test_store_import.cpp)
  target_link_libraries(test_store_import
    cube_bathymetry_store_import
    marine_mbes_backscatter_store::marine_mbes_backscatter_store  # backscatter tests (#80)
  )

  # Publish-equivalence safety net for the MapSheet->GeoMapSheet migration (#21).
  ament_add_gtest(test_publish_equivalence test/test_publish_equivalence.cpp)
  target_link_libraries(test_publish_equivalence cube_bathymetry_grid_projection)

  # Draft-tile persistence round-trip (#21): save -> store load() -> values match.
  ament_add_gtest(test_persistence test/test_persistence.cpp)
  target_link_libraries(test_persistence
    cube_bathymetry_store_import
    marine_bathymetry_store::marine_bathymetry_store
  )

  # Anti-entropy phase 2 (#106): full catalog across eviction, disk-serve
  # without LRU churn, cold-consumer convergence (+ resident-only-catalog
  # negative control).
  ament_add_gtest(test_anti_entropy_disk_serve test/test_anti_entropy_disk_serve.cpp)
  target_link_libraries(test_anti_entropy_disk_serve
    cube_bathymetry_store_import
    cube_bathymetry_quantize_tile
    marine_bathymetry_store::marine_bathymetry_store
    marine_tiled_raster_store::marine_tiled_raster_store
  )

  # Long-duration bounding (#70): resident tile count stays bounded under a long
  # track while the on-disk store keeps growing (bounded-RSS proxy).
  ament_add_gtest(test_tile_eviction_rss test/test_tile_eviction_rss.cpp)
  target_link_libraries(test_tile_eviction_rss
    cube_bathymetry_store_import
    marine_bathymetry_store::marine_bathymetry_store
  )

  # Bounded == unbounded equivalence for the offline import accumulator (#92):
  # an eviction-forcing budget reproduces the unbounded bathy + backscatter store
  # exactly (lossless persist-then-drop + reload-on-revisit), and a persist
  # failure never drops a tile.
  # TIMEOUT 300: the eviction cases run ~44 s against the 60 s ament default,
  # too little headroom on a loaded or slower machine (cube_bathymetry#143).
  ament_add_gtest(test_import_eviction test/test_import_eviction.cpp TIMEOUT 300)
  target_link_libraries(test_import_eviction
    cube_bathymetry_store_import
    marine_bathymetry_store::marine_bathymetry_store
    marine_mbes_backscatter_store::marine_mbes_backscatter_store
  )

  # Batch-regen exactness (#96): the scatter/gather rebuild produces a byte-exact
  # bathy + backscatter store vs a single-pass unbounded ImportAccumulator.
  ament_add_gtest(test_batch_regen test/test_batch_regen.cpp)
  target_link_libraries(test_batch_regen
    cube_bathymetry_level_plan   # LevelPlan/ReconCollector for the mixed-level case (#143)
    cube_bathymetry_store_import
    marine_bathymetry_store::marine_bathymetry_store
    marine_mbes_backscatter_store::marine_mbes_backscatter_store
  )

  # Survey-index dirty-tile query (#111, ADR-0002): in-memory SQLite fixture,
  # verifies the L14->L10 rollup, the one-tile conservative margin, contributing
  # bags, and the no-new-bags / bag-not-indexed empty cases. The DryRunCliContract
  # tests additionally execute the built batch_regen_bag binary against an on-disk
  # index, so its path is compiled in and the dependency is explicit.
  ament_add_gtest(test_survey_index_query test/test_survey_index_query.cpp)
  target_link_libraries(test_survey_index_query
    cube_bathymetry_survey_index_query
    marine_survey_index::marine_survey_index_core
    SQLite::SQLite3
  )
  target_compile_definitions(test_survey_index_query PRIVATE
    BATCH_REGEN_BAG_EXE="$<TARGET_FILE:batch_regen_bag>"
  )
  add_dependencies(test_survey_index_query batch_regen_bag)

  # Depth-adaptive level planning (#143): count grid + level of aggregation.
  ament_add_gtest(test_count_grid test/test_count_grid.cpp)
  target_link_libraries(test_count_grid cube_bathymetry_level_plan)
  ament_add_gtest(test_level_plan test/test_level_plan.cpp)
  target_link_libraries(test_level_plan cube_bathymetry_level_plan)
  ament_add_gtest(test_build_fingerprint test/test_build_fingerprint.cpp)
  target_link_libraries(test_build_fingerprint cube_bathymetry_level_plan)
  ament_add_gtest(test_recon test/test_recon.cpp)
  target_link_libraries(test_recon cube_bathymetry_level_plan)

  # Mixed-level import (#143): single-level equivalence against the fixed-level
  # path, parents estimated under children, and one RAM budget across levels.
  ament_add_gtest(test_mixed_level_import test/test_mixed_level_import.cpp TIMEOUT 300)
  target_link_libraries(test_mixed_level_import
    cube_bathymetry_store_import
    cube_bathymetry_level_plan
    marine_bathymetry_store::marine_bathymetry_store
    marine_mbes_backscatter_store::marine_mbes_backscatter_store
  )
  # The CLI-contract cases run the built import_bag (and batch_regen_bag)
  # binaries for their argument validation (a bad depth-adaptive policy, an
  # unreadable --backscatter-curve, must fail before any bag opens).
  target_compile_definitions(test_mixed_level_import PRIVATE
    IMPORT_BAG_EXE="$<TARGET_FILE:import_bag>"
    BATCH_REGEN_EXE="$<TARGET_FILE:batch_regen_bag>"
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv"
  )
  add_dependencies(test_mixed_level_import import_bag batch_regen_bag)

  # End-to-end smoke test over a REAL sonar bag (#143/#162). Nothing else in
  # the suite reaches import_bag's main() past argument validation, so the
  # two-phase spill/replay and its abort paths were reviewed by inspection
  # only. The 3,000-ping excerpt is survey data referenced by path (18 MB, not
  # committed); where it is unreachable every case SKIPS with the reason
  # printed -- see test/test_real_bag_smoke.cpp and .agents/ci_local_extra.sh,
  # which surfaces that skip as a named CI line rather than a silent pass.
  ament_add_gtest(test_real_bag_smoke test/test_real_bag_smoke.cpp TIMEOUT 600)
  target_link_libraries(test_real_bag_smoke cube_bathymetry_level_plan)
  target_compile_definitions(test_real_bag_smoke PRIVATE
    IMPORT_BAG_EXE="$<TARGET_FILE:import_bag>"
    BATCH_REGEN_EXE="$<TARGET_FILE:batch_regen_bag>"
    MODE_TABLE_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/test/data/angular_response_table_v1.csv"
  )
  add_dependencies(test_real_bag_smoke import_bag batch_regen_bag)
endif()

# The installed public header store_import.h (#include'd by downstream consumers
# of the exported cube_bathymetry_store_import target) pulls in both store
# packages' headers, so re-export them as transitive dependencies — a downstream
# find_package(cube_bathymetry) then resolves their include paths/targets without
# its own find_package. (marine_bathymetry_store was a pre-existing gap here;
# marine_mbes_backscatter_store is new with #80.)
# OpenSSL (#172): the exported cube_bathymetry_level_plan links OpenSSL::Crypto
# (the fingerprint's SHA-256), so a downstream find_package(cube_bathymetry)
# must find OpenSSL too or that imported target names a target that does not
# exist.
ament_export_dependencies(
  rclcpp marine_bathymetry_store marine_mbes_backscatter_store marine_backscatter OpenSSL)

# Export old-style CMake variables
ament_export_include_directories(include/${PROJECT_NAME})
ament_export_libraries(cube_bathymetry)

# Export modern CMake targets
ament_export_targets(export_${PROJECT_NAME})

ament_package()
