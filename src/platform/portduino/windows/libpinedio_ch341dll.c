// libpinedio API over WCH's CH341DLL, replacing the libusb backend on Windows:
// libusb would need Zadig to rebind the driver, CH341DLL ships with CH341PAR.

#if defined(ARCH_PORTDUINO) && defined(_WIN32)

#include "libpinedio-usb.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

// Must come first: it makes the headers below define their GUIDs and property keys here.
#include <initguid.h>

#include <cfgmgr32.h>
#include <devpkey.h>
#include <winioctl.h>

#include <usbiodef.h>
#include <usbioctl.h>

// Pins are the CH341's D0-D7: CS 0, Reset 2, SCK 3, MOSI 5, IRQ 6, MISO 7.
// CH341Set_D5_D0 reaches only the outputs; D6/D7 are read via CH341GetInput.
#define CH341_MAX_OUTPUT_PIN 5

// iMode bit 7: SPI bit order, 1 = MSB first. The SX1262 is MSB-first, and doing
// it in hardware avoids upstream's per-byte reverse_byte() over the whole buffer.
#define CH341_STREAM_MODE_SPI_MSB_FIRST 0x80

// Matches upstream's poll interval, so IRQ latency is the same as on Linux.
#define PIN_POLL_INTERVAL_MS (1000 / 30)

typedef HANDLE(WINAPI *ch341_open_t)(ULONG);
typedef VOID(WINAPI *ch341_close_t)(ULONG);
typedef BOOL(WINAPI *ch341_set_stream_t)(ULONG, ULONG);
typedef BOOL(WINAPI *ch341_stream_spi4_t)(ULONG, ULONG, ULONG, PVOID);
typedef BOOL(WINAPI *ch341_set_d5_d0_t)(ULONG, ULONG, ULONG);
typedef BOOL(WINAPI *ch341_get_input_t)(ULONG, PULONG);
typedef PVOID(WINAPI *ch341_get_device_name_t)(ULONG);

static struct {
    HMODULE dll;
    ch341_open_t open;
    ch341_close_t close;
    ch341_set_stream_t set_stream;
    ch341_stream_spi4_t stream_spi4;
    ch341_set_d5_d0_t set_d5_d0;
    ch341_get_input_t get_input;
    ch341_get_device_name_t get_device_name;
} ch341;

// Single adapter, matching Ch341Hal's spiChannel of 0. Multiple sticks would
// need this and the device index threaded through pinedio_inst.
static ULONG ch341_index = 0;

// D0-D5 direction and output state, applied together by CH341Set_D5_D0.
static ULONG pin_dir_out = 0;
static ULONG pin_state = 0;

// Serializes DLL access between the caller and the poll thread.
static pthread_mutex_t usb_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_t poll_thread;
static volatile bool poll_thread_exit = false;
static int int_running_cnt = 0;
// Poll threads not returned yet, self-detached ones included: pinedio_deinit() waits it out.
static int poll_threads_alive = 0;
static pthread_cond_t poll_thread_gone = PTHREAD_COND_INITIALIZER;
// Set once pinedio_deinit() starts tearing down; no further attachment is accepted.
static bool deinit_started = false;
// True on any poll thread, superseded ones included: a successor overwrites poll_thread, so the
// handle cannot answer that.
static __thread bool this_is_poll_thread = false;

// CH341PAR installs the 64-bit library as CH341DLLA64.DLL and the 32-bit one as
// CH341DLL.DLL, so try the name matching this process first.
static const char *const ch341_dll_names[] = {
#ifdef _WIN64
    "CH341DLLA64.DLL",
    "CH341DLL.DLL",
#else
    "CH341DLL.DLL",
    "CH341DLLA64.DLL",
#endif
};

// The DLL is not redistributable, so it is resolved at runtime: without it
// pinedio_init() fails and Ch341Hal throws, as it does for a missing device.
static bool load_dll(void)
{
    if (ch341.dll)
        return true;
    for (size_t i = 0; i < sizeof(ch341_dll_names) / sizeof(ch341_dll_names[0]); i++) {
        ch341.dll = LoadLibraryA(ch341_dll_names[i]);
        if (ch341.dll)
            break;
    }
    if (!ch341.dll) {
        fprintf(stderr, "CH341DLL not found; install the WCH CH341PAR driver\n");
        return false;
    }
    ch341.open = (ch341_open_t)(void *)GetProcAddress(ch341.dll, "CH341OpenDevice");
    ch341.close = (ch341_close_t)(void *)GetProcAddress(ch341.dll, "CH341CloseDevice");
    ch341.set_stream = (ch341_set_stream_t)(void *)GetProcAddress(ch341.dll, "CH341SetStream");
    ch341.stream_spi4 = (ch341_stream_spi4_t)(void *)GetProcAddress(ch341.dll, "CH341StreamSPI4");
    ch341.set_d5_d0 = (ch341_set_d5_d0_t)(void *)GetProcAddress(ch341.dll, "CH341Set_D5_D0");
    ch341.get_input = (ch341_get_input_t)(void *)GetProcAddress(ch341.dll, "CH341GetInput");
    ch341.get_device_name = (ch341_get_device_name_t)(void *)GetProcAddress(ch341.dll, "CH341GetDeviceName");

    if (!ch341.open || !ch341.close || !ch341.set_stream || !ch341.stream_spi4 || !ch341.set_d5_d0 || !ch341.get_input) {
        fprintf(stderr, "CH341DLL is missing expected exports\n");
        FreeLibrary(ch341.dll);
        ch341.dll = NULL;
        return false;
    }
    return true;
}

// Returns the number of bytes read, 0 on failure.
static size_t read_descriptor(HANDLE hub, ULONG port, UCHAR type, UCHAR index, void *out, size_t len)
{
    union {
        USB_DESCRIPTOR_REQUEST request;
        UCHAR raw[sizeof(USB_DESCRIPTOR_REQUEST) + UCHAR_MAX];
    } buf;
    const DWORD header = sizeof(buf.request);
    DWORD got = 0;

    if (len > UCHAR_MAX)
        return 0;
    memset(&buf, 0, sizeof(buf));
    buf.request.ConnectionIndex = port;
    buf.request.SetupPacket.wValue = (USHORT)(type << 8 | index);
    buf.request.SetupPacket.wLength = (USHORT)len;
    if (!DeviceIoControl(hub, IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION, &buf, header + (DWORD)len, &buf, header + (DWORD)len,
                         &got, NULL) ||
        got <= header)
        return 0;
    memcpy(out, buf.raw + header, got - header);
    return got - header;
}

// Meshtastic sticks keep their name as plain ASCII with a device ID behind it. Windows discards that as a
// malformed string descriptor, so ask the parent hub for the raw bytes, which is what libusb returns on Linux.
static bool read_product_string(const char *device_name, char *out, size_t len)
{
    WCHAR path[MAX_PATH];
    WCHAR id[MAX_DEVICE_ID_LEN];
    DEVPROPTYPE type;
    DEVINST device, parent;
    ULONG port = 0;
    ULONG size = sizeof(id);

    if (!MultiByteToWideChar(CP_ACP, 0, device_name, -1, path, MAX_PATH) ||
        CM_Get_Device_Interface_PropertyW(path, &DEVPKEY_Device_InstanceId, &type, (PBYTE)id, &size, 0) != CR_SUCCESS ||
        CM_Locate_DevNodeW(&device, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return false;
    size = sizeof(port);
    if (CM_Get_DevNode_Registry_PropertyW(device, CM_DRP_ADDRESS, NULL, &port, &size, 0) != CR_SUCCESS ||
        CM_Get_Parent(&parent, device, 0) != CR_SUCCESS ||
        CM_Get_Device_IDW(parent, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS ||
        CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_USB_HUB, id, path, MAX_PATH,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return false;

    HANDLE hub = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hub == INVALID_HANDLE_VALUE)
        return false;
    USB_DEVICE_DESCRIPTOR desc;
    const bool ok = read_descriptor(hub, port, USB_DEVICE_DESCRIPTOR_TYPE, 0, &desc, sizeof(desc)) == sizeof(desc) &&
                    desc.iProduct != 0 &&
                    read_descriptor(hub, port, USB_STRING_DESCRIPTOR_TYPE, desc.iProduct, out, len) > 0;
    CloseHandle(hub);
    return ok;
}

static int32_t apply_pins(void)
{
    if (!ch341.set_d5_d0(ch341_index, pin_dir_out, pin_state))
        return -1;
    return 0;
}

int32_t pinedio_set_option(struct pinedio_inst *inst, enum pinedio_option option, uint32_t value)
{
    if (option < PINEDIO_OPTION_MAX)
        inst->options[option] = value;
    return 0;
}

int32_t pinedio_init(struct pinedio_inst *inst, void *driver)
{
    (void)driver;
    inst->in_error = false;
    deinit_started = false; // statics outlive a destroyed instance; a re-init reopens the door
    for (int i = 0; i < PINEDIO_INT_PIN_MAX; i++)
        inst->interrupts[i].callback = NULL;

    if (!load_dll())
        return -1;

    if (ch341.open(ch341_index) == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "CH341OpenDevice(%lu) failed; is the adapter plugged in?\n", ch341_index);
        return -2;
    }

    // Default speed (bits 0-1 = 01) plus MSB-first.
    if (!ch341.set_stream(ch341_index, 0x01 | CH341_STREAM_MODE_SPI_MSB_FIRST)) {
        fprintf(stderr, "CH341SetStream failed\n");
        ch341.close(ch341_index);
        return -3;
    }

    pin_dir_out = 0;
    pin_state = 0;

    // CH341DLL exposes no USB serial string. Leaving it empty is safe: on Windows
    // getMacAddr() uses the host adapter. The device path stands in for an unreadable product name.
    inst->serial_number[0] = '\0';
    memset(inst->product_string, 0, sizeof(inst->product_string));
    if (ch341.get_device_name) {
        const char *name = (const char *)ch341.get_device_name(ch341_index);
        if (name && !read_product_string(name, inst->product_string, sizeof(inst->product_string) - 1))
            strncpy(inst->product_string, name, sizeof(inst->product_string) - 1);
    }
    return 0;
}

int32_t pinedio_set_pin_mode(struct pinedio_inst *inst, uint32_t pin, uint32_t mode)
{
    (void)inst;
    if (pin > CH341_MAX_OUTPUT_PIN)
        return 0; // D6/D7 are input-only; nothing to configure

    // Under the lock: the poll thread's callback can drive GPIO concurrently.
    pthread_mutex_lock(&usb_mutex);
    if (mode)
        pin_dir_out |= (1u << pin);
    else
        pin_dir_out &= ~(1u << pin);
    pthread_mutex_unlock(&usb_mutex);
    // Upstream defers the device write to the next digital_write; do the same so
    // the direction and level land together.
    return 0;
}

int32_t pinedio_digital_write(struct pinedio_inst *inst, uint32_t pin, bool active)
{
    if (pin > CH341_MAX_OUTPUT_PIN)
        return -1;

    // Mutate and apply as one critical section, or a concurrent write loses its
    // update when apply_pins() reads a half-updated pin_state.
    pthread_mutex_lock(&usb_mutex);
    if (active)
        pin_state |= (1u << pin);
    else
        pin_state &= ~(1u << pin);
    int32_t ret = apply_pins();
    pthread_mutex_unlock(&usb_mutex);
    if (ret < 0)
        inst->in_error = true;
    return ret;
}

int32_t pinedio_set_cs(struct pinedio_inst *inst, bool active)
{
    return pinedio_digital_write(inst, 0, active); // D0 is CS
}

static int32_t read_input(uint32_t *out)
{
    ULONG status = 0;
    if (!ch341.get_input(ch341_index, &status))
        return -1;
    *out = (uint32_t)status;
    return 0;
}

int32_t pinedio_digital_read(struct pinedio_inst *inst, uint32_t pin)
{
    uint32_t status = 0;
    pthread_mutex_lock(&usb_mutex);
    int32_t ret = read_input(&status);
    pthread_mutex_unlock(&usb_mutex);
    if (ret < 0) {
        inst->in_error = true;
        return ret;
    }
    return (status & (1u << pin)) ? 1 : 0; // bits 7-0 are D7-D0
}

int32_t pinedio_get_irq_state(struct pinedio_inst *inst, uint32_t pin)
{
    return pinedio_digital_read(inst, pin);
}

int32_t pinedio_transceive(struct pinedio_inst *inst, uint8_t *write_buf, uint8_t *read_buf, uint32_t count)
{
    if (count == 0)
        return 0;

    // CH341StreamSPI4 is full duplex over one in/out buffer.
    uint8_t stack_buf[64];
    uint8_t *buf = count <= sizeof(stack_buf) ? stack_buf : (uint8_t *)malloc(count);
    if (!buf)
        return -1;
    memcpy(buf, write_buf, count);

    // Bit 7 clear: leave chip select alone. Ch341Hal sets PINEDIO_OPTION_AUTO_CS
    // to 0 and lets RadioLib drive NSS through digitalWrite.
    ULONG cs = 0;
    if (inst->options[PINEDIO_OPTION_AUTO_CS])
        cs = 0x80; // enable, D0 active low

    pthread_mutex_lock(&usb_mutex);
    BOOL ok = ch341.stream_spi4(ch341_index, cs, count, buf);
    pthread_mutex_unlock(&usb_mutex);

    if (ok && read_buf)
        memcpy(read_buf, buf, count);
    if (buf != stack_buf)
        free(buf);

    if (!ok) {
        inst->in_error = true;
        return -1;
    }
    return 0;
}

int32_t pinedio_write_read(struct pinedio_inst *inst, uint8_t *writearr, uint32_t writecnt, uint8_t *readarr, uint32_t readcnt)
{
    uint32_t total = writecnt + readcnt;
    uint8_t stack_buf[64];
    uint8_t *buf = total <= sizeof(stack_buf) ? stack_buf : (uint8_t *)malloc(total);
    if (!buf)
        return -1;
    memcpy(buf, writearr, writecnt);
    memset(buf + writecnt, 0, readcnt);

    int32_t ret = pinedio_transceive(inst, buf, buf, total);
    if (ret == 0)
        memcpy(readarr, buf + writecnt, readcnt);
    if (buf != stack_buf)
        free(buf);
    return ret;
}

// CH341SetIntRoutine only fires on the INT# pin, but the adapter wires DIO1 to
// D6, so poll D6 instead, at upstream's rate and edge semantics.
static void *pin_poll_thread_fn(void *arg)
{
    struct pinedio_inst *inst = (struct pinedio_inst *)arg;
    bool should_exit = false;
    this_is_poll_thread = true;

    while (!should_exit) {
        uint32_t input = 0;
        pthread_mutex_lock(&usb_mutex);
        int32_t ret = read_input(&input);
        pthread_mutex_unlock(&usb_mutex);
        if (ret < 0) {
            inst->in_error = true;
            fprintf(stderr, "CH341 poll: failed to read input\n");
            break;
        }
        inst->in_error = false;

        pthread_mutex_lock(&usb_mutex);
        for (uint8_t int_pin = 0; int_pin < PINEDIO_INT_PIN_MAX; int_pin++) {
            struct pinedio_inst_int *inst_int = &inst->interrupts[int_pin];
            // Copy under the lock: pinedio_deattach_interrupt() could NULL it
            // once we drop the lock to make the call.
            void (*cb)(void) = inst_int->callback;
            if (cb == NULL)
                continue;
            uint8_t state = (input & (1u << int_pin)) != 0;
            if (inst_int->previous_state != 255 && inst_int->previous_state != state) {
                enum pinedio_int_mode mode =
                    (!inst_int->previous_state && state) ? PINEDIO_INT_MODE_RISING : PINEDIO_INT_MODE_FALLING;
                if (inst_int->mode & mode) {
                    // Callback re-enters this library, so drop the lock first.
                    pthread_mutex_unlock(&usb_mutex);
                    cb();
                    pthread_mutex_lock(&usb_mutex);
                    // A re-arm during the callback hands the pin to a successor with
                    // previous_state reset to 255; our older sample must not become its baseline.
                    if (poll_thread_exit || !pthread_equal(poll_thread, pthread_self()))
                        break;
                    // Same thread, same sentinel: it was not 255 when this branch was entered.
                    if (inst_int->previous_state == 255)
                        continue;
                }
            }
            inst_int->previous_state = state;
        }
        // A re-attach can start the successor and clear the exit flag before we read it, so the
        // handle is the tiebreak: stand down rather than poll alongside it.
        should_exit = poll_thread_exit || !pthread_equal(poll_thread, pthread_self());
        pthread_mutex_unlock(&usb_mutex);
        if (should_exit)
            break; // no point sleeping on the way out, and it keeps a deinit wait short
        Sleep(PIN_POLL_INTERVAL_MS);
    }

    // Last touch of inst: after this a deinit may free it and close the device.
    pthread_mutex_lock(&usb_mutex);
    poll_threads_alive--;
    pthread_cond_broadcast(&poll_thread_gone);
    pthread_mutex_unlock(&usb_mutex);
    return NULL;
}

int32_t pinedio_attach_interrupt(struct pinedio_inst *inst, enum pinedio_int_pin int_pin, enum pinedio_int_mode int_mode,
                                 void (*callback)(void))
{
    if (int_pin >= PINEDIO_INT_PIN_MAX)
        return -1;

    int32_t res = 0;
    pthread_mutex_lock(&usb_mutex);
    if (deinit_started) {
        pthread_mutex_unlock(&usb_mutex);
        return -1;
    }
    bool was_attached = inst->interrupts[int_pin].callback != NULL;
    inst->interrupts[int_pin].previous_state = 255;
    inst->interrupts[int_pin].mode = int_mode;
    inst->interrupts[int_pin].callback = callback;

    // Only a new attachment changes the refcount. Re-attaching an armed pin
    // (RadioLib does this) must not reach 0 and spawn a second poll thread.
    if (!was_attached) {
        if (int_running_cnt == 0) {
            poll_thread_exit = false;
            res = pthread_create(&poll_thread, NULL, pin_poll_thread_fn, inst);
            if (res != 0) {
                fprintf(stderr, "CH341: failed to start poll thread: %d\n", res);
                inst->interrupts[int_pin].callback = NULL;
                pthread_mutex_unlock(&usb_mutex);
                return res;
            }
            poll_threads_alive++;
        }
        int_running_cnt++;
    }
    pthread_mutex_unlock(&usb_mutex);
    return res;
}

int32_t pinedio_deattach_interrupt(struct pinedio_inst *inst, enum pinedio_int_pin int_pin)
{
    if (int_pin >= PINEDIO_INT_PIN_MAX)
        return -1;

    pthread_t thread_to_join;
    pthread_mutex_lock(&usb_mutex);
    bool was_attached = inst->interrupts[int_pin].callback != NULL;
    inst->interrupts[int_pin].callback = NULL;
    if (was_attached)
        int_running_cnt--;
    bool stop = was_attached && int_running_cnt == 0;
    if (stop) {
        poll_thread_exit = true;
        // Copy the handle: a concurrent attach could overwrite poll_thread once
        // the lock is dropped, and we would join the wrong thread.
        thread_to_join = poll_thread;
    }
    pthread_mutex_unlock(&usb_mutex);

    // Joining under the lock would deadlock against the poll thread taking it.
    // Called from the poll thread's own callback there is no one left to join it, so detach.
    if (stop && pthread_equal(thread_to_join, pthread_self()))
        pthread_detach(thread_to_join);
    else if (stop)
        pthread_join(thread_to_join, NULL);
    return 0;
}

void pinedio_deinit(struct pinedio_inst *inst)
{
    pthread_t thread_to_join;
    pthread_mutex_lock(&usb_mutex);
    bool stop = int_running_cnt > 0;
    poll_thread_exit = true;
    int_running_cnt = 0;
    if (stop)
        thread_to_join = poll_thread; // copy before dropping the lock, as above
    // pthread_cond_wait() below drops the mutex: an attach getting in would start a poll thread we
    // then wait on forever, or tear the device out from under.
    deinit_started = true;
    // A self-detached thread is not joinable but still reads inst, so wait every live one out.
    // Waiting when we are one would deadlock: only it can decrement the count.
    bool self_is_poll = this_is_poll_thread;
    while (poll_threads_alive > 0 && !self_is_poll)
        pthread_cond_wait(&poll_thread_gone, &usb_mutex);
    pthread_mutex_unlock(&usb_mutex);

    // Keyed on the handle, not on self_is_poll: a superseded thread calling this is not the one
    // named by poll_thread, and has already detached itself.
    if (stop && !pthread_equal(thread_to_join, pthread_self()))
        pthread_join(thread_to_join, NULL);

    if (ch341.dll)
        ch341.close(ch341_index);
    inst->in_error = false;
}

#endif // ARCH_PORTDUINO && _WIN32
