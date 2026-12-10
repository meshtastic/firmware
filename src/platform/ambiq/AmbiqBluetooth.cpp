#include "configuration.h"
#if !MESHTASTIC_EXCLUDE_BLUETOOTH
#include "AmbiqBluetooth.h"
#include "PowerFSM.h"
#include "PowerMon.h"
#include "concurrency/LockGuard.h"
#include "concurrency/OSThread.h"
#include "error.h"
#include "main.h"
#include "mesh/PhoneAPI.h"
#include "mesh/mesh-pb-constants.h"
#include <NimBLEDevice.h>
#include <atomic>

#define QUEUE_SIZE 3

static NimBLEServer *server;
static NimBLECharacteristic *fromNum, *fromRadio, *logRadio, *batteryLevel;
static uint8_t fromRadioBytes[meshtastic_FromRadio_size]; // used by onRead only
static uint8_t lastToRadio[MAX_TO_FROM_RADIO_SIZE];
static size_t lastToRadioLen;
static std::atomic<bool> closePending{false};
static bool advertiseWanted = true; // false while BLE is shut down

// NimBLE host internal. This host reports a peripheral connection only after the remote version and features arrive,
// and the bench saw one that never got reported, so the link state comes from the host's list of connections and not
// from the connect and disconnect events.
extern "C" uint16_t ble_hs_atomic_first_conn_handle(void);
static bool bleStarted = false;
static uint16_t link()
{
    // The host mutex exists only after NimBLEDevice::init(); a log line before that gets here through sendLog()
    return bleStarted ? ble_hs_atomic_first_conn_handle() : BLE_HS_CONN_HANDLE_NONE;
}
static int lastBatteryLevel = -1;

struct Packet {
    size_t len;
    uint8_t bytes[MAX_TO_FROM_RADIO_SIZE];
};

// Fixed-size FIFO shared by the NimBLE host task and the main task
struct PacketQueue {
    concurrency::Lock lock;
    std::atomic<size_t> count{0};
    Packet slots[QUEUE_SIZE];

    bool push(const uint8_t *bytes, size_t len)
    {
        concurrency::LockGuard guard(&lock);
        if (count >= QUEUE_SIZE)
            return false;
        slots[count].len = len;
        memcpy(slots[count].bytes, bytes, len);
        count++;
        return true;
    }

    size_t pop(uint8_t *bytes)
    {
        concurrency::LockGuard guard(&lock);
        if (!count)
            return 0;
        size_t len = slots[0].len;
        memcpy(bytes, slots[0].bytes, len);
        for (size_t i = 1; i < count; i++)
            slots[i - 1] = slots[i];
        count--;
        return len;
    }

    void clear()
    {
        concurrency::LockGuard guard(&lock);
        count = 0;
    }
};

/*
  Same design as src/nimble/NimbleBluetooth.cpp: the NimBLE host task runs onWrite and onRead, the main task
  runs runOnce, and only the main task calls into PhoneAPI.
  - onWrite pushes into fromPhone; runOnce pops and calls handleToRadio.
  - onRead sets waitingForRead and polls; runOnce calls getFromRadio, pushes into toPhone, clears the flag;
    onRead pops. Outside STATE_SEND_PACKETS runOnce preloads toPhone, which speeds up the config download.
  - onDisconnect only sets closePending; runOnce calls close().
*/
class BluetoothPhoneAPI : public PhoneAPI, public concurrency::OSThread
{
  public:
    PacketQueue fromPhone, toPhone;
    std::atomic<bool> waitingForRead{false};

    BluetoothPhoneAPI() : concurrency::OSThread("AmbiqBluetooth") { api_type = TYPE_BLE; }

    void wake()
    {
        setIntervalFromNow(0);
        concurrency::mainDelay.interrupt();
    }

  protected:
    int32_t runOnce() override
    {
        // The next run is set first and runOnce returns -1, so a wake() from the host task after this line wins and work
        // queued before it is seen below. A returned delay would overwrite such a wake (OSThread::run). The 5 s poll
        // keeps the advertising in step with the state.
        setIntervalFromNow(5000);
        if (closePending.exchange(false)) {
            close();
            toPhone.clear(); // anything fetched for the old session after onDisconnect cleared it
        }
        if (!serviceAdvertising()) {
            setIntervalFromNow(200); // the host is still re-syncing after a reset
            return -1;
        }
        // Writes before reads: a client sends wantConfig and reads the answer right away
        while (fromPhone.count || waitingForRead || canPreload()) {
            size_t len = fromPhone.pop(scratch);
            if (len)
                handleToRadio(scratch, len);
            if (waitingForRead || canPreload()) {
                len = getFromRadio(scratch);
                if (len && !toPhone.push(scratch, len))
                    LOG_ERROR("BLE toPhone queue full, drop FromRadio");
                waitingForRead = false; // only after the push
            }
        }
        return -1;
    }

    // As on ESP32, advertising is handled here and not in the host task. It follows the state, so no event can get lost:
    // on while BLE is wanted and there is no link, else off. This also stops the advertising that NimBLE restarts by
    // itself after a host reset (NimBLEAdvertising::onHostSync) while BLE is off, and drops a link made then.
    // ponytail: that advertising runs until the next poll (up to 5 s); wake this thread from the host's reset callback
    // if that ever matters. False while the host is not synced.
    bool serviceAdvertising()
    {
        if (!ble_hs_synced())
            return false;
        uint16_t handle = link();
        bool advertising = NimBLEDevice::getAdvertising()->isAdvertising();
        if (!advertiseWanted) {
            if (advertising)
                NimBLEDevice::stopAdvertising();
            if (handle != BLE_HS_CONN_HANDLE_NONE)
                ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        } else if (handle == BLE_HS_CONN_HANDLE_NONE && !advertising && !NimBLEDevice::startAdvertising()) {
            LOG_WARN("BLE advertising start failed, retry at the next poll"); // also right after a host re-sync
        }
        return true;
    }

    // Not in STATE_SEND_PACKETS: a mesh packet fetched early is lost if the link drops before the read
    bool canPreload()
    {
        return link() != BLE_HS_CONN_HANDLE_NONE && isConnected() && !isSendingPackets() && toPhone.count < QUEUE_SIZE;
    }

    void onConfigStart() override
    {
        uint16_t handle = link();
        if (handle != BLE_HS_CONN_HANDLE_NONE)
            server->updateConnParams(handle, 6, 12, 0, 600); // 7.5-15 ms interval for the config download
    }

    void onConfigComplete() override
    {
        uint16_t handle = link();
        if (handle != BLE_HS_CONN_HANDLE_NONE)
            server->updateConnParams(handle, 24, 40, 2, 600); // 30-50 ms, latency 2 to save power
    }

    void onNowHasData(uint32_t fromRadioNum) override
    {
        PhoneAPI::onNowHasData(fromRadioNum);
        fromNum->setValue(fromRadioNum);
        fromNum->notify();
    }

    bool checkIsConnected() override { return link() != BLE_HS_CONN_HANDLE_NONE; }

  private:
    uint8_t scratch[MAX_TO_FROM_RADIO_SIZE];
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
        LOG_INFO("BLE connected to %s, handle %u", info.getAddress().toString().c_str(), info.getConnHandle());
        updateStatus(meshtastic::BluetoothStatus::ConnectionState::CONNECTED);
    }

    void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int reason) override
    {
        LOG_INFO("BLE disconnected, reason 0x%x", reason);
        lastToRadioLen = 0; // or the first packet of the next connection may look like a duplicate
        if (bluetoothPhoneAPI) {
            bluetoothPhoneAPI->fromPhone.clear();
            bluetoothPhoneAPI->toPhone.clear();
            bluetoothPhoneAPI->waitingForRead = false;
            closePending = true; // runOnce then also restarts advertising
            bluetoothPhoneAPI->wake();
        }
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
            LOG_INFO("BLE pair success, handle %u", info.getConnHandle());
            updateStatus(meshtastic::BluetoothStatus::ConnectionState::CONNECTED);
        } else {
            LOG_INFO("BLE pair failed");
            updateStatus(meshtastic::BluetoothStatus::ConnectionState::DISCONNECTED);
        }
    }
};

// Runs in the NimBLE host task: queue for the main task, never call PhoneAPI here
class ToRadioEvents : public NimBLECharacteristicCallbacks
{
    void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &) override
    {
        NimBLEAttValue value = c->getValue();
        size_t len = value.length() < sizeof(lastToRadio) ? value.length() : sizeof(lastToRadio);
        if (len == lastToRadioLen && memcmp(lastToRadio, value.data(), len) == 0) {
            LOG_DEBUG("Drop dup ToRadio packet we just saw");
            return;
        }
        if (!bluetoothPhoneAPI->fromPhone.push(value.data(), len)) {
            LOG_WARN("BLE fromPhone queue full, drop ToRadio (%u bytes)", len);
            return;
        }
        memcpy(lastToRadio, value.data(), len);
        lastToRadioLen = len;
        bluetoothPhoneAPI->wake();
    }
};

// Runs in the NimBLE host task. A 0-byte answer during the config download breaks some clients, so wait for the
// main task, up to about 20 s as on ESP32 (the main task can be busy that long at startup).
class FromRadioEvents : public NimBLECharacteristicCallbacks
{
    void onRead(NimBLECharacteristic *c, NimBLEConnInfo &) override
    {
        if (!bluetoothPhoneAPI->toPhone.count) {
            bluetoothPhoneAPI->waitingForRead = true;
            for (int tries = 0; bluetoothPhoneAPI->waitingForRead && tries < 4000; tries++) {
                bluetoothPhoneAPI->wake();
                delay(tries < 20 ? 1 : 5);
            }
        }
        size_t numBytes = bluetoothPhoneAPI->toPhone.pop(fromRadioBytes);
        c->setValue(fromRadioBytes, numBytes);
        if (numBytes)
            bluetoothPhoneAPI->wake(); // preload the next one
    }
};

static ServerEvents serverEvents;
static ToRadioEvents toRadioEvents;
static FromRadioEvents fromRadioEvents;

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

    bluetoothPhoneAPI = new BluetoothPhoneAPI();
    NimBLEService *mesh = server->createService(MESH_SERVICE_UUID);
    mesh->createCharacteristic(TORADIO_UUID, NIMBLE_PROPERTY::WRITE | secureWrite, MAX_TO_FROM_RADIO_SIZE)
        ->setCallbacks(&toRadioEvents);
    fromRadio = mesh->createCharacteristic(FROMRADIO_UUID, NIMBLE_PROPERTY::READ | secure, sizeof(fromRadioBytes));
    fromRadio->setCallbacks(&fromRadioEvents);
    fromNum = mesh->createCharacteristic(FROMNUM_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY | secure, 4);
    fromNum->setValue((uint32_t)0);
    logRadio = mesh->createCharacteristic(
        LOGRADIO_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::INDICATE | secure, 512);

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
    if (advertiseWanted) {
        advertising->start();
        LOG_INFO("Advertise");
    }
}

void AmbiqBluetooth::shutdown()
{
    if (!bleStarted)
        return;
    LOG_INFO("Disable NimBLE bluetooth");
    advertiseWanted = false;
    NimBLEDevice::stopAdvertising();
    uint16_t handle = link();
    if (handle != BLE_HS_CONN_HANDLE_NONE)
        server->disconnect(handle);
}

void AmbiqBluetooth::startDisabled()
{
    advertiseWanted = false; // before setup(), which then does not advertise
    setup();
    if (!bleStarted)
        return;
    NimBLEDevice::setPower(-10); // the lowest level of the controller
    LOG_INFO("Disable NimBLE BT (tx power min, advertise stopped)");
}

void AmbiqBluetooth::resumeAdvertising()
{
    if (!bleStarted)
        return;
    advertiseWanted = true;
    NimBLEDevice::startAdvertising();
}

void AmbiqBluetooth::clearBonds()
{
    LOG_INFO("Clear bluetooth bonds");
    NimBLEDevice::deleteAllBonds();
}

bool AmbiqBluetooth::isConnected()
{
    return link() != BLE_HS_CONN_HANDLE_NONE;
}

int AmbiqBluetooth::getRssi()
{
    int8_t rssi;
    uint16_t handle = link();
    return handle != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_rssi(handle, &rssi) == 0 ? rssi : 0;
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
        if (!ambiqBluetooth) { // switched off at runtime, it stays set up and its owner shut it down
            ambiqBluetooth = new AmbiqBluetooth();
            ambiqBluetooth->startDisabled();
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
