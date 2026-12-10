#include "configuration.h"
#if !MESHTASTIC_EXCLUDE_BLUETOOTH
#include "AmbiqBluetooth.h"
#include "PowerFSM.h"
#include "PowerMon.h"
#include "error.h"
#include "main.h"
#include "mesh/PhoneAPI.h"
#include "mesh/mesh-pb-constants.h"
#include <NimBLEDevice.h>

static NimBLEServer *server;
static NimBLECharacteristic *fromNum, *fromRadio, *logRadio, *batteryLevel;
static uint8_t fromRadioBytes[meshtastic_FromRadio_size];
static uint8_t lastToRadio[MAX_TO_FROM_RADIO_SIZE];
static uint16_t connHandle = BLE_HS_CONN_HANDLE_NONE;
static int lastBatteryLevel = -1;

class BluetoothPhoneAPI : public PhoneAPI
{
    void onNowHasData(uint32_t fromRadioNum) override
    {
        PhoneAPI::onNowHasData(fromRadioNum);
        fromNum->setValue(fromRadioNum);
        fromNum->notify();
    }

    bool checkIsConnected() override { return server && server->getConnectedCount() > 0; }

  public:
    BluetoothPhoneAPI() { api_type = TYPE_BLE; }
};

static BluetoothPhoneAPI *bluetoothPhoneAPI;

static void updateStatus(meshtastic::BluetoothStatus::ConnectionState state)
{
    meshtastic::BluetoothStatus status(state);
    bluetoothStatus->updateStatus(&status);
}

class ServerEvents : public NimBLEServerCallbacks
{
    void onConnect(NimBLEServer *, NimBLEConnInfo &info) override
    {
        connHandle = info.getConnHandle();
        LOG_INFO("BLE connected to %s", info.getAddress().toString().c_str());
#ifdef MESHTASTIC_PHONEAPI_ACCESS_CONTROL
        // A new link starts unauthenticated, also after a quick reconnect
        if (bluetoothPhoneAPI)
            bluetoothPhoneAPI->setAdminAuthorized(false);
#endif
        updateStatus(meshtastic::BluetoothStatus::ConnectionState::CONNECTED);
    }

    void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int reason) override
    {
        LOG_INFO("BLE disconnected, reason 0x%x", reason);
        connHandle = BLE_HS_CONN_HANDLE_NONE;
        if (bluetoothPhoneAPI)
            bluetoothPhoneAPI->close();
        memset(lastToRadio, 0, sizeof(lastToRadio)); // or the first packet of the next connection may look like a duplicate
        updateStatus(meshtastic::BluetoothStatus::ConnectionState::DISCONNECTED);
    }

    uint32_t onPassKeyDisplay() override
    {
        uint32_t passkey = config.bluetooth.mode == meshtastic_Config_BluetoothConfig_PairingMode_FIXED_PIN
                               ? config.bluetooth.fixed_pin
                               : random(1000000);
        char textkey[8];
        snprintf(textkey, sizeof(textkey), "%06lu", (unsigned long)passkey);
        LOG_INFO("BLE pair process started with passkey %.3s %s", textkey, textkey + 3);
        powerFSM.trigger(EVENT_BLUETOOTH_PAIR);
        meshtastic::BluetoothStatus status{std::string(textkey)};
        bluetoothStatus->updateStatus(&status);
        return passkey;
    }

    void onAuthenticationComplete(NimBLEConnInfo &info) override
    {
        if (info.isEncrypted()) {
            LOG_INFO("BLE pair success");
            updateStatus(meshtastic::BluetoothStatus::ConnectionState::CONNECTED);
        } else {
            LOG_INFO("BLE pair failed");
            updateStatus(meshtastic::BluetoothStatus::ConnectionState::DISCONNECTED);
        }
    }
};

class ToRadioEvents : public NimBLECharacteristicCallbacks
{
    void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &) override
    {
        NimBLEAttValue value = c->getValue();
        size_t len = value.length() < sizeof(lastToRadio) ? value.length() : sizeof(lastToRadio);
        if (memcmp(lastToRadio, value.data(), len) != 0) {
            memcpy(lastToRadio, value.data(), len);
            bluetoothPhoneAPI->handleToRadio(value.data(), len);
        } else {
            LOG_DEBUG("Drop dup ToRadio packet we just saw");
        }
    }
};

// The phone reads fromRadio when fromNum says there is something; fill it with the next message now
class FromRadioEvents : public NimBLECharacteristicCallbacks
{
    void onRead(NimBLECharacteristic *c, NimBLEConnInfo &) override
    {
        size_t numBytes = bluetoothPhoneAPI->getFromRadio(fromRadioBytes);
        c->setValue(fromRadioBytes, numBytes);
    }
};

static ServerEvents serverEvents;
static ToRadioEvents toRadioEvents;
static FromRadioEvents fromRadioEvents;
static bool bleStarted = false;

void AmbiqBluetooth::setup()
{
    LOG_INFO("Init the NimBLE module");
    if (!NimBLEDevice::init(getDeviceName())) {
        LOG_ERROR("NimBLE init failed, no BLE until reboot");
        RECORD_CRITICALERROR(meshtastic_CriticalErrorCode_UNSPECIFIED);
        return;
    }
    bleStarted = true;

    uint32_t secure = 0;
    if (config.bluetooth.mode != meshtastic_Config_BluetoothConfig_PairingMode_NO_PIN) {
        NimBLEDevice::setSecurityAuth(true, true, true); // bonding, MITM, secure connections
        NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
        secure = NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::READ_AUTHEN;
    }
    uint32_t secureWrite = secure ? NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN : 0;

    server = NimBLEDevice::createServer();
    server->setCallbacks(&serverEvents, false);
    server->advertiseOnDisconnect(true);

    bluetoothPhoneAPI = new BluetoothPhoneAPI();
    NimBLEService *mesh = server->createService(MESH_SERVICE_UUID);
    mesh->createCharacteristic(TORADIO_UUID, NIMBLE_PROPERTY::WRITE | secureWrite, MAX_TO_FROM_RADIO_SIZE)
        ->setCallbacks(&toRadioEvents);
    fromRadio = mesh->createCharacteristic(FROMRADIO_UUID, NIMBLE_PROPERTY::READ | secure, sizeof(fromRadioBytes));
    fromRadio->setCallbacks(&fromRadioEvents);
    fromNum = mesh->createCharacteristic(FROMNUM_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY | secure, 4);
    fromNum->setValue((uint32_t)0);
    logRadio = mesh->createCharacteristic(LOGRADIO_UUID,
                                          NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::INDICATE | secure,
                                          512);

    NimBLEService *dis = server->createService("180A");
    dis->createCharacteristic("2A24", NIMBLE_PROPERTY::READ)->setValue(optstr(HW_VERSION));
    dis->createCharacteristic("2A26", NIMBLE_PROPERTY::READ)->setValue(optstr(APP_VERSION));

    NimBLEService *bas = server->createService("180F");
    batteryLevel = bas->createCharacteristic("2A19", NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY, 1);
    batteryLevel->setValue((uint8_t)0); // unknown until the first measurement
    lastBatteryLevel = 0;
    server->start();

    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    advertising->addServiceUUID(MESH_SERVICE_UUID);
    advertising->setName(getDeviceName());
    advertising->enableScanResponse(true);
    advertising->setMinInterval(32);  // 20 ms, in units of 0.625 ms
    advertising->setMaxInterval(668); // 417.5 ms
    advertising->start();
    LOG_INFO("Advertise");
}

void AmbiqBluetooth::shutdown()
{
    if (!bleStarted)
        return;
    LOG_INFO("Disable NimBLE bluetooth");
    server->advertiseOnDisconnect(false);
    NimBLEDevice::stopAdvertising();
    if (connHandle != BLE_HS_CONN_HANDLE_NONE)
        server->disconnect(connHandle);
}

void AmbiqBluetooth::startDisabled()
{
    setup();
    if (!bleStarted)
        return;
    NimBLEDevice::stopAdvertising();
    NimBLEDevice::setPower(-10); // the lowest level of the controller
    LOG_INFO("Disable NimBLE BT (tx power min, advertise stopped)");
}

void AmbiqBluetooth::resumeAdvertising()
{
    if (!bleStarted)
        return;
    server->advertiseOnDisconnect(true);
    NimBLEDevice::startAdvertising();
}

void AmbiqBluetooth::clearBonds()
{
    LOG_INFO("Clear bluetooth bonds");
    NimBLEDevice::deleteAllBonds();
}

bool AmbiqBluetooth::isConnected()
{
    return server && server->getConnectedCount() > 0;
}

int AmbiqBluetooth::getRssi()
{
    int8_t rssi;
    return connHandle != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_rssi(connHandle, &rssi) == 0 ? rssi : 0;
}

void AmbiqBluetooth::sendLog(const uint8_t *logMessage, size_t length)
{
    if (!isConnected() || length > 512)
        return;
    logRadio->setValue(logMessage, length);
    logRadio->notify();
}

void updateBatteryLevel(uint8_t level)
{
    if (!batteryLevel)
        return;
    if (level > 100)
        level = 100;
    if (level == lastBatteryLevel)
        return;
    lastBatteryLevel = level;
    batteryLevel->setValue(level);
    batteryLevel->notify();
}

void clearBonds()
{
    if (ambiqBluetooth)
        ambiqBluetooth->clearBonds();
}

void setBluetoothEnable(bool enable)
{
    // A disabled BLE is still set up once, as on nRF52, then stays silent
    if (!config.bluetooth.enabled) {
        static bool initialized = false;
        if (!initialized) {
            ambiqBluetooth = new AmbiqBluetooth();
            ambiqBluetooth->startDisabled();
            initialized = true;
        }
        return;
    }

    if (enable) {
        powerMon->setState(meshtastic_PowerMon_State_BT_On);
        if (!ambiqBluetooth) {
            ambiqBluetooth = new AmbiqBluetooth();
            ambiqBluetooth->setup();
        } else {
            ambiqBluetooth->resumeAdvertising();
        }
    } else if (ambiqBluetooth) {
        powerMon->clearState(meshtastic_PowerMon_State_BT_On);
        ambiqBluetooth->shutdown();
    }
}
#endif
