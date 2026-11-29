#include "matter_setup.h"

#include "commissionable_data.h"
#include "device_info.h"
#include "ota.h"
#include "purifier.h"

#include <esp_log.h>
#include <esp_matter.h>
#include <esp_matter_ota.h>
#include <sdkconfig.h>

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/clusters/air-quality-server/AirQualityCluster.h>
#include <app/clusters/ota-requestor/ExtendedOTARequestorDriver.h>
#include <app/clusters/ota-requestor/OTARequestorInterface.h>
#include <app/clusters/fan-control-server/FanControlCluster.h>
#include <app/clusters/fan-control-server/fan-control-delegate.h>
#include <app/clusters/resource-monitoring-server/ResourceMonitoringCluster.h>
#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <clusters/resource_monitor/integration.h>
#include <data_model_provider/esp_matter_data_model_provider.h>
#include <platform/CHIPDeviceLayer.h>
#include <setup_payload/OnboardingCodesUtil.h>
#include <setup_payload/QRCodeSetupPayloadGenerator.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace chip::app::Clusters::FanControl {
FanControlCluster *FindClusterOnEndpoint(EndpointId endpoint_id);
void SetDefaultDelegate(EndpointId endpoint_id, Delegate *delegate);
} // namespace chip::app::Clusters::FanControl

static const char *const TAG = "matter";

using namespace chip::app::Clusters;
namespace DeviceEventType = chip::DeviceLayer::DeviceEventType;
using chip::Protocols::InteractionModel::Status;
using levoit_matter::MatterView;
using levoit_matter::Request;
using levoit_matter::RequestKind;

namespace {

uint16_t purifier_endpoint = 0;
uint16_t air_quality_endpoint = 0;
uint16_t sleep_endpoint = 0;
uint16_t display_endpoint = 0;
uint16_t child_lock_endpoint = 0;

bool pushing = false;
constexpr uint32_t NO_ATTRIBUTE = 0xFFFFFFFF;
uint32_t fan_written_attribute = NO_ATTRIBUTE;
uint8_t fan_written_value = 0;
bool fan_speed_written = false;
std::atomic<bool> network_ready{false};
std::atomic<bool> display_dark{false};

void post(RequestKind kind, uint8_t value = 0) {
  if (!levoit_matter::purifier_post({kind, value}))
    ESP_LOGW(TAG, "request queue full");
}

void set_wifi_led(levoit_matter::WifiLed state) {
  post(RequestKind::WIFI_LED, static_cast<uint8_t>(state));
}

class FanDelegate final : public FanControl::Delegate {
public:
  FanDelegate() : FanControl::Delegate(chip::kInvalidEndpointId) {}

  Status HandleStep(FanControl::StepDirectionEnum, bool, bool) override {
    return Status::UnsupportedCommand;
  }

  void OnWindSettingChanged(chip::BitMask<FanControl::WindBitmap> value) override {
    if (pushing || !levoit_matter::purifier_ready())
      return;
    post(RequestKind::SLEEP, value.Has(FanControl::WindBitmap::kSleepWind) ? 1 : 0);
  }

  void OnFanDriveStateChanged(const FanControl::FanDriveState &state) override {
    if (pushing || !levoit_matter::purifier_ready())
      return;
    uint8_t level_max = levoit_matter::purifier_model().level_max;
    uint32_t written = fan_written_attribute;
    uint8_t written_value = fan_written_value;
    bool speed_written = fan_speed_written;
    fan_written_attribute = NO_ATTRIBUTE;
    fan_speed_written = false;
    ESP_LOGI(TAG, "fan write attr=%04x value=%u -> mode=%u percent=%d speed=%d",
             static_cast<unsigned>(written & 0xFFFF), written_value,
             static_cast<unsigned>(state.mode),
             state.percentSetting.IsNull() ? -1 : state.percentSetting.Value(),
             state.speedSetting.IsNull() ? -1 : state.speedSetting.Value());
    switch (state.mode) {
    case FanControl::FanModeEnum::kOff:
      post(RequestKind::FAN_OFF);
      return;
    case FanControl::FanModeEnum::kAuto:
    case FanControl::FanModeEnum::kSmart:
      post(RequestKind::FAN_AUTO);
      return;
    default:
      break;
    }
    if (written == FanControl::Attributes::FanMode::Id && !speed_written) {
      post(RequestKind::FAN_RESUME);
      return;
    }
    if (written == FanControl::Attributes::SpeedSetting::Id && written_value >= 1 &&
        written_value <= level_max) {
      post(RequestKind::FAN_LEVEL, written_value);
      return;
    }
    uint8_t percent = written == FanControl::Attributes::PercentSetting::Id
                          ? written_value
                          : state.percentSetting.IsNull() ? 0 : state.percentSetting.Value();
    if (percent > 0)
      post(RequestKind::FAN_LEVEL, levoit_matter::percent_to_level(percent, level_max));
    else if (!state.speedSetting.IsNull() && state.speedSetting.Value() >= 1 &&
             state.speedSetting.Value() <= level_max)
      post(RequestKind::FAN_LEVEL, state.speedSetting.Value());
    else
      post(RequestKind::FAN_RESUME, 0);
  }
};

class FilterDelegate final : public ResourceMonitoring::Delegate {
public:
  CHIP_ERROR Init() override { return CHIP_NO_ERROR; }
  Status PreResetCondition() override {
    post(RequestKind::FILTER_RESET);
    return Status::Success;
  }
};

FanDelegate fan_delegate;
FilterDelegate filter_delegate;

void attach_delegates() {
  FanControl::SetDefaultDelegate(purifier_endpoint, &fan_delegate);
  CHIP_ERROR err = ResourceMonitoring::SetDefaultDelegate(
      purifier_endpoint, HepaFilterMonitoring::Id, &filter_delegate);
  if (err != CHIP_NO_ERROR)
    ESP_LOGW(TAG, "filter delegate not attached: %" CHIP_ERROR_FORMAT, err.Format());
}

void report_switch(uint16_t endpoint, bool on) {
  if (endpoint == 0)
    return;
  esp_matter_attr_val_t value = esp_matter_bool(on);
  esp_matter::attribute::report(endpoint, OnOff::Id, OnOff::Attributes::OnOff::Id,
                                &value);
}

void apply_view(const MatterView &view) {
  pushing = true;

  if (auto *fan = FanControl::FindClusterOnEndpoint(purifier_endpoint)) {
    switch (view.fan_mode) {
    case levoit_matter::FanModeView::OFF:
      fan->SetFanMode(FanControl::FanModeEnum::kOff);
      break;
    case levoit_matter::FanModeView::AUTO:
      fan->SetFanMode(FanControl::FanModeEnum::kAuto);
      break;
    default: {
      auto before = fan->GetPercentSetting();
      fan->SetPercentSetting(
          chip::app::DataModel::MakeNullable<chip::Percent>(view.percent_setting));
      fan->SetSpeedSetting(
          chip::app::DataModel::MakeNullable<uint8_t>(view.speed_current));
      auto after = fan->GetPercentSetting();
      if (before.IsNull() || before.Value() != view.percent_setting)
        ESP_LOGI(TAG, "fan percent corrected %d -> %d",
                 before.IsNull() ? -1 : before.Value(),
                 after.IsNull() ? -1 : after.Value());
      break;
    }
    }
    if (view.current_valid) {
      fan->SetPercentCurrent(view.percent_current);
      fan->SetSpeedCurrent(view.speed_current);
    }
    chip::BitMask<FanControl::WindBitmap> wind;
    if (view.sleep)
      wind.Set(FanControl::WindBitmap::kSleepWind);
    fan->SetWindSetting(wind);
  }

  if (auto *filter = ResourceMonitoring::GetClusterInstance(
          purifier_endpoint, HepaFilterMonitoring::Id)) {
    filter->UpdateCondition(view.filter_percent);
    filter->UpdateChangeIndication(
        static_cast<ResourceMonitoring::ChangeIndicationEnum>(view.change_indication));
  }

  if (air_quality_endpoint != 0) {
    auto *air_quality =
        esp_matter::data_model::provider::get_instance().registry().Get(
            {air_quality_endpoint, AirQuality::Id});
    if (air_quality != nullptr)
      static_cast<AirQualityCluster *>(air_quality)
          ->SetAirQuality(static_cast<AirQuality::AirQualityEnum>(view.air_quality));

    esp_matter_attr_val_t pm25 = esp_matter_nullable_float(
        view.pm25_valid ? nullable<float>(static_cast<float>(view.pm25))
                        : nullable<float>());
    esp_matter::attribute::report(
        air_quality_endpoint, Pm25ConcentrationMeasurement::Id,
        Pm25ConcentrationMeasurement::Attributes::MeasuredValue::Id, &pm25);
  }

  report_switch(purifier_endpoint, view.fan_mode != levoit_matter::FanModeView::OFF);
  if (device_info_set_local_config_disabled(view.child_lock))
    esp_matter::data_model::provider::get_instance().ReportAttributeChanged(
        chip::app::AttributePathParams(0, BasicInformation::Id,
                                       BasicInformation::Attributes::LocalConfigDisabled::Id));
  display_dark.store(view.sleep || view.fan_mode == levoit_matter::FanModeView::OFF);
  report_switch(sleep_endpoint, view.sleep);
  report_switch(display_endpoint, view.display);
  report_switch(child_lock_endpoint, view.child_lock);

  pushing = false;
}

void apply_view_work(intptr_t context) {
  auto *view = reinterpret_cast<MatterView *>(context);
  apply_view(*view);
  delete view;
}

esp_err_t attribute_callback(esp_matter::attribute::callback_type_t type,
                             uint16_t endpoint_id, uint32_t cluster_id,
                             uint32_t attribute_id, esp_matter_attr_val_t *value,
                             void *) {
  if (type == esp_matter::attribute::PRE_UPDATE && !pushing && value != nullptr &&
      cluster_id == FanControl::Id && endpoint_id == purifier_endpoint) {
    fan_written_attribute = attribute_id;
    fan_written_value = value->val.u8;
    if (attribute_id == FanControl::Attributes::PercentSetting::Id ||
        attribute_id == FanControl::Attributes::SpeedSetting::Id)
      fan_speed_written = true;
    return ESP_OK;
  }
  if (type != esp_matter::attribute::PRE_UPDATE || pushing ||
      cluster_id != OnOff::Id || attribute_id != OnOff::Attributes::OnOff::Id ||
      value == nullptr)
    return ESP_OK;
  if (!levoit_matter::purifier_ready())
    return ESP_OK;
  uint8_t on = value->val.b ? 1 : 0;
  if (endpoint_id == 0)
    return ESP_OK;
  if (endpoint_id == purifier_endpoint) {
    ESP_LOGI(TAG, "power write %u", on);
    post(RequestKind::POWER, on);
    return ESP_OK;
  }
  if (endpoint_id == display_endpoint && on && display_dark.load()) {
    ESP_LOGI(TAG, "display on refused: the purifier is asleep or off");
    return ESP_ERR_INVALID_STATE;
  }
  if (endpoint_id == sleep_endpoint)
    post(RequestKind::SLEEP, on);
  else if (endpoint_id == display_endpoint)
    post(RequestKind::DISPLAY, on);
  else if (endpoint_id == child_lock_endpoint)
    post(RequestKind::CHILD_LOCK, on);
  return ESP_OK;
}

void reset_everything() {
  ota_token_restore_default();
  esp_matter::factory_reset();
}

esp_err_t identification_callback(esp_matter::identification::callback_type_t type,
                                  uint16_t, uint8_t, uint8_t, void *) {
  if (type == esp_matter::identification::START)
    post(RequestKind::IDENTIFY, 1);
  else if (type == esp_matter::identification::STOP)
    post(RequestKind::IDENTIFY, 0);
  return ESP_OK;
}

bool has_fabric() {
  return chip::Server::GetInstance().GetFabricTable().FabricCount() > 0;
}

void event_callback(const ChipDeviceEvent *event, intptr_t) {
  switch (event->Type) {
  case DeviceEventType::kServerReady:
    attach_delegates();
    break;
  case DeviceEventType::kInterfaceIpAddressChanged: {
    auto change = event->InterfaceIpAddressChanged.Type;
    if (change == chip::DeviceLayer::InterfaceIpChangeType::kIpV4_Assigned ||
        change == chip::DeviceLayer::InterfaceIpChangeType::kIpV6_Assigned) {
      network_ready.store(true);
      if (has_fabric()) {
        set_wifi_led(levoit_matter::WifiLed::SOLID);
        ota_server_start();
      }
    } else if (change == chip::DeviceLayer::InterfaceIpChangeType::kIpV4_Lost) {
      network_ready.store(false);
      set_wifi_led(levoit_matter::WifiLed::BLINK);
    }
    break;
  }
  case DeviceEventType::kCommissioningComplete:
    ESP_LOGI(TAG, "commissioning complete");
    set_wifi_led(levoit_matter::WifiLed::SOLID);
    ota_server_start();
    break;
  case DeviceEventType::kFabricRemoved:
    if (!has_fabric()) {
      ESP_LOGW(TAG, "last fabric removed, resetting to pairing mode");
      post(RequestKind::CHILD_LOCK, 0);
      CHIP_ERROR err = chip::DeviceLayer::SystemLayer().StartTimer(
          chip::System::Clock::Milliseconds32(1500),
          [](chip::System::Layer *, void *) { reset_everything(); },
          nullptr);
      if (err != CHIP_NO_ERROR)
        reset_everything();
    }
    break;
  default:
    break;
  }
}

bool create_purifier_endpoint(esp_matter::node_t *node) {
  namespace cluster = esp_matter::cluster;
  const levoit_matter::ModelSpec &model = levoit_matter::purifier_model();

  esp_matter::endpoint::air_purifier::config_t config;
  config.identify.identify_type =
      chip::to_underlying(Identify::IdentifyTypeEnum::kVisibleIndicator);
  config.fan_control.fan_mode_sequence = static_cast<uint8_t>(
      model.has_auto ? FanControl::FanModeSequenceEnum::kOffHighAuto
                     : FanControl::FanModeSequenceEnum::kOffHigh);
  config.fan_control.delegate = &fan_delegate;
  esp_matter::endpoint_t *endpoint = esp_matter::endpoint::air_purifier::create(
      node, &config, esp_matter::ENDPOINT_FLAG_NONE, nullptr);
  if (endpoint == nullptr)
    return false;
  purifier_endpoint = esp_matter::endpoint::get_id(endpoint);

  esp_matter::cluster_t *fan = cluster::get(endpoint, FanControl::Id);
  if (fan == nullptr)
    return false;
  cluster::fan_control::feature::multi_speed::config_t multi_speed;
  multi_speed.speed_max = model.level_max;
  if (cluster::fan_control::feature::multi_speed::add(fan, &multi_speed) != ESP_OK)
    return false;
  if (model.has_auto && cluster::fan_control::feature::fan_auto::add(fan) != ESP_OK)
    return false;
  cluster::fan_control::feature::wind::config_t wind;
  wind.wind_support = chip::to_underlying(FanControl::WindBitmap::kSleepWind);
  if (cluster::fan_control::feature::wind::add(fan, &wind) != ESP_OK)
    return false;

  cluster::on_off::config_t power;
  esp_matter::cluster_t *on_off =
      cluster::on_off::create(endpoint, &power, esp_matter::CLUSTER_FLAG_SERVER);
  if (on_off == nullptr || cluster::on_off::command::create_on(on_off) == nullptr ||
      cluster::on_off::command::create_toggle(on_off) == nullptr)
    return false;

  uint8_t filter_percent = levoit_matter::purifier_filter_percent();
  cluster::hepa_filter_monitoring::config_t filter_config;
  filter_config.delegate = &filter_delegate;
  esp_matter::cluster_t *filter = cluster::hepa_filter_monitoring::create(
      endpoint, &filter_config, esp_matter::CLUSTER_FLAG_SERVER);
  if (filter == nullptr)
    return false;
  if (esp_matter::attribute::create(
          filter, HepaFilterMonitoring::Attributes::DegradationDirection::Id,
          esp_matter::ATTRIBUTE_FLAG_NONE,
          esp_matter_enum8(static_cast<uint8_t>(
              ResourceMonitoring::DegradationDirectionEnum::kDown))) == nullptr)
    return false;
  cluster::hepa_filter_monitoring::feature::condition::config_t condition;
  condition.condition = filter_percent;
  condition.degradation_direction =
      static_cast<uint8_t>(ResourceMonitoring::DegradationDirectionEnum::kDown);
  if (cluster::hepa_filter_monitoring::feature::condition::add(filter, &condition) != ESP_OK)
    return false;
  if (cluster::hepa_filter_monitoring::feature::warning::add(filter) != ESP_OK)
    return false;
  return cluster::hepa_filter_monitoring::command::create_reset_condition(filter) != nullptr;
}

bool create_air_quality_endpoint(esp_matter::node_t *node) {
  namespace cluster = esp_matter::cluster;

  esp_matter::endpoint::air_quality_sensor::config_t config;
  config.identify.identify_type =
      chip::to_underlying(Identify::IdentifyTypeEnum::kVisibleIndicator);
  esp_matter::endpoint_t *endpoint =
      esp_matter::endpoint::air_quality_sensor::create(
          node, &config, esp_matter::ENDPOINT_FLAG_NONE, nullptr);
  if (endpoint == nullptr)
    return false;
  air_quality_endpoint = esp_matter::endpoint::get_id(endpoint);

  esp_matter::cluster_t *air_quality = cluster::get(endpoint, AirQuality::Id);
  if (air_quality == nullptr ||
      cluster::air_quality::feature::fair::add(air_quality) != ESP_OK ||
      cluster::air_quality::feature::moderate::add(air_quality) != ESP_OK)
    return false;

  cluster::pm25_concentration_measurement::config_t pm25;
  pm25.measurement_medium = 0;
  pm25.feature_flags =
      cluster::concentration_measurement::feature::numeric_measurement::get_id();
  pm25.features.numeric_measurement.min_measured_value = nullable<float>(0.0f);
  pm25.features.numeric_measurement.max_measured_value = nullable<float>(1000.0f);
  pm25.features.numeric_measurement.measurement_unit = 4;
  return cluster::pm25_concentration_measurement::create(
             endpoint, &pm25, esp_matter::CLUSTER_FLAG_SERVER) != nullptr;
}

uint16_t create_switch_endpoint(esp_matter::node_t *node, uint8_t number,
                                const char *label) {
  constexpr uint8_t NAMESPACE_COMMON_NUMBER = 0x07;
  esp_matter::endpoint::on_off_plug_in_unit::config_t config;
  esp_matter::endpoint_t *endpoint =
      esp_matter::endpoint::on_off_plug_in_unit::create(
          node, &config, esp_matter::ENDPOINT_FLAG_NONE, nullptr);
  if (endpoint == nullptr)
    return 0;

  chip::app::DataModel::Provider::SemanticTag tag;
  tag.mfgCode.SetNull();
  tag.namespaceID = NAMESPACE_COMMON_NUMBER;
  tag.tag = number;
  tag.label.SetValue(chip::app::DataModel::MakeNullable(chip::CharSpan::fromCharString(label)));
  esp_matter::cluster_t *descriptor = esp_matter::cluster::get(endpoint, Descriptor::Id);
  if (descriptor == nullptr ||
      esp_matter::cluster::descriptor::feature::tag_list::add(descriptor) != ESP_OK ||
      esp_matter::endpoint::set_semantic_tags(endpoint, &tag, 1) != ESP_OK)
    ESP_LOGW(TAG, "label '%s' not attached", label);
  return esp_matter::endpoint::get_id(endpoint);
}

void print_onboarding_codes(bool factory) {
  if (factory) {
    printf("[pairing] setup code is on the label made by tools/factory.sh\n");
    fflush(stdout);
    return;
  }
  static char buffer[chip::QRCodeBasicSetupPayloadGenerator::kMaxQRCodeBase38RepresentationLength + 1];
  static char url[256];
  chip::RendezvousInformationFlags flags(chip::RendezvousInformationFlag::kBLE);

  chip::MutableCharSpan qr(buffer);
  if (GetQRCode(qr, flags) == CHIP_NO_ERROR) {
    printf("[pairing] QR code: %.*s\n", static_cast<int>(qr.size()), qr.data());
    if (GetQRCodeUrl(url, sizeof(url), qr) == CHIP_NO_ERROR)
      printf("[pairing] QR image: %s\n", url);
  }
  chip::MutableCharSpan manual(buffer);
  if (GetManualPairingCode(manual, flags) == CHIP_NO_ERROR)
    printf("[pairing] manual code: %.*s\n", static_cast<int>(manual.size()),
           manual.data());
  fflush(stdout);
}

class OtaDriver final : public chip::DeviceLayer::ExtendedOTARequestorDriver {
public:
  void UpdateAvailable(const chip::UpdateDescription &update,
                       chip::System::Clock::Seconds32 delay) override {
    if (ota_image_unconfirmed()) {
      ESP_LOGW(TAG, "update refused: the running image is not confirmed yet");
      TEMPORARY_RETURN_IGNORED mRequestor->CancelImageUpdate();
      return;
    }
    ExtendedOTARequestorDriver::UpdateAvailable(update, delay);
  }
};

OtaDriver ota_driver;

} // namespace

esp_err_t matter_setup_start() {
  bool factory_setup_code = commissionable_data_install();
  device_info_install();

  esp_matter::node::config_t node_config;
  esp_matter::node_t *node =
      esp_matter::node::create(&node_config, attribute_callback, identification_callback);
  if (node == nullptr)
    return ESP_FAIL;

  esp_matter::cluster_t *basic = esp_matter::cluster::get(
      esp_matter::endpoint::get(node, 0), BasicInformation::Id);
  static char product_url[64];
  strlcpy(product_url, device_info_product_url(), sizeof(product_url));
  if (basic == nullptr ||
      esp_matter::cluster::basic_information::attribute::create_product_url(
          basic, product_url, strlen(product_url)) == nullptr)
    ESP_LOGW(TAG, "product URL not added");
  if (basic == nullptr ||
      esp_matter::cluster::basic_information::attribute::create_local_config_disabled(
          basic, false) == nullptr)
    ESP_LOGW(TAG, "local config lock not added");
  device_info_on_local_config_write([](bool disabled) {
    if (pushing || !levoit_matter::purifier_ready())
      return;
    post(RequestKind::CHILD_LOCK, disabled ? 1 : 0);
  });

  if (!create_purifier_endpoint(node))
    return ESP_FAIL;
  if (levoit_matter::purifier_model().has_air_quality &&
      !create_air_quality_endpoint(node))
    return ESP_FAIL;
  sleep_endpoint = create_switch_endpoint(node, 1, "Sleep");
  if (sleep_endpoint == 0)
    return ESP_FAIL;
#if CONFIG_LEVOIT_DISPLAY_SWITCH
  display_endpoint = create_switch_endpoint(node, 2, "Display");
  if (display_endpoint == 0)
    return ESP_FAIL;
#endif
#if CONFIG_LEVOIT_CHILD_LOCK_SWITCH
  child_lock_endpoint = create_switch_endpoint(node, 3, "Child Lock");
  if (child_lock_endpoint == 0)
    return ESP_FAIL;
#endif
  ESP_LOGI(TAG, "endpoints: purifier=%u air_quality=%u sleep=%u display=%u child_lock=%u",
           purifier_endpoint, air_quality_endpoint, sleep_endpoint,
           display_endpoint, child_lock_endpoint);

  static esp_matter_ota_requestor_impl_t ota_impl = {.driver = &ota_driver};
  esp_matter_ota_config_t ota_config = {};
  ota_config.impl = &ota_impl;
  esp_matter_ota_requestor_set_config(ota_config);

  esp_err_t err = esp_matter::start(event_callback);
  if (err != ESP_OK)
    return err;

  CHIP_ERROR scheduled = chip::DeviceLayer::PlatformMgr().ScheduleWork([](intptr_t) {
    attach_delegates();
    if (!has_fabric())
      set_wifi_led(levoit_matter::WifiLed::BLINK);
    if (auto *filter = ResourceMonitoring::GetClusterInstance(
            purifier_endpoint, HepaFilterMonitoring::Id)) {
      uint8_t percent = levoit_matter::purifier_filter_percent();
      filter->UpdateCondition(percent);
      filter->UpdateChangeIndication(
          static_cast<ResourceMonitoring::ChangeIndicationEnum>(
              levoit_matter::change_indication_from_percent(percent)));
    }
    ESP_LOGI(TAG, "paired controllers: %u",
             chip::Server::GetInstance().GetFabricTable().FabricCount());
  });
  if (scheduled != CHIP_NO_ERROR)
    ESP_LOGW(TAG, "post-start work not scheduled: %" CHIP_ERROR_FORMAT, scheduled.Format());

  print_onboarding_codes(factory_setup_code);
  return ESP_OK;
}

bool matter_publish(const MatterView &view) {
  auto *copy = new MatterView(view);
  CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
      apply_view_work, reinterpret_cast<intptr_t>(copy));
  if (err != CHIP_NO_ERROR) {
    delete copy;
    ESP_LOGW(TAG, "publish not scheduled: %" CHIP_ERROR_FORMAT, err.Format());
    return false;
  }
  return true;
}

void matter_factory_reset() {
  CHIP_ERROR err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
      [](intptr_t) { reset_everything(); });
  if (err != CHIP_NO_ERROR)
    ESP_LOGE(TAG, "factory reset not scheduled: %" CHIP_ERROR_FORMAT, err.Format());
}

bool matter_network_ready() { return network_ready.load(); }
