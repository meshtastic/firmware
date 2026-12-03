/**
 * @file xmodem.cpp
 * @brief Implementation of XMODEM protocol for Meshtastic devices.
 *
 * This file contains the implementation of the XMODEM protocol for Meshtastic devices. It is based on the XMODEM implementation
 * by Georges Menie (www.menie.org) and has been adapted for protobuf encapsulation.
 *
 * The XMODEM protocol is used for reliable transmission of binary data over a serial connection. This implementation supports
 * both sending and receiving of data.
 *
 * The XModemAdapter class provides the main functionality for the protocol, including CRC calculation, packet handling, and
 * control signal sending.
 *
 * @copyright Copyright (c) 2001-2019 Georges Menie
 * @author
 * @author
 * @date
 */
/***********************************************************************************************************************
 * based on XMODEM implementation by Georges Menie (www.menie.org)
 ***********************************************************************************************************************
 * Copyright 2001-2019 Georges Menie (www.menie.org)
 * All rights reserved.
 *
 * Adapted for protobuf encapsulation. this is not really Xmodem any more.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *     * Neither the name of the University of California, Berkeley nor the
 *       names of its contributors may be used to endorse or promote products
 *       derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE REGENTS AND CONTRIBUTORS BE LIABLE FOR ANY
 * DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
 * ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 **********************************************************************************************************************/

#include "xmodem.h"
#include "SPILock.h"
#include "graphics/fontpack/FontPacks.h"
#include <cstring>

#ifdef FSCom

XModemAdapter xModem;

XModemAdapter::XModemAdapter() {}

bool XModemAdapter::isValidFilename(const char *name)
{
    if (!name || name[0] == '\0')
        return false;
    const bool driveLetter = (name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z');
    if (driveLetter && name[1] == ':')
        return false;
    // Reject any ".." path component. Absolute paths and subdirectories are fine; they stay within
    // the filesystem root, so only traversal out of it needs blocking.
    for (const char *seg = name; *seg;) {
        const char *slash = strpbrk(seg, "/\\");
        const size_t len = slash ? (size_t)(slash - seg) : strlen(seg);
        if (len == 2 && seg[0] == '.' && seg[1] == '.')
            return false;
        if (!slash)
            break;
        seg = slash + 1;
    }
    return true;
}

/**
 * Calculates the CRC-16 CCITT checksum of the given buffer.
 *
 * @param buffer The buffer to calculate the checksum for.
 * @param length The length of the buffer.
 * @return The calculated checksum.
 */
unsigned short XModemAdapter::crc16_ccitt(const pb_byte_t *buffer, int length)
{
    unsigned short crc16 = 0;
    while (length != 0) {
        crc16 = (unsigned char)(crc16 >> 8) | (crc16 << 8);
        crc16 ^= *buffer;
        crc16 ^= (unsigned char)(crc16 & 0xff) >> 4;
        crc16 ^= (crc16 << 8) << 4;
        crc16 ^= ((crc16 & 0xff) << 4) << 1;
        buffer++;
        length--;
    }

    return crc16;
}

/**
 * Calculates the checksum of the given buffer and compares it to the given
 * expected checksum. Returns 1 if the checksums match, 0 otherwise.
 *
 * @param buf The buffer to calculate the checksum of.
 * @param sz The size of the buffer.
 * @param tcrc The expected checksum.
 * @return 1 if the checksums match, 0 otherwise.
 */
int XModemAdapter::check(const pb_byte_t *buf, int sz, unsigned short tcrc)
{
    return crc16_ccitt(buf, sz) == tcrc;
}

void XModemAdapter::sendControl(meshtastic_XModem_Control c)
{
    xmodemStore = meshtastic_XModem_init_zero;
    xmodemStore.control = c;
    LOG_DEBUG("XModem: Notify Send control %d", c);
    packetReady.notifyObservers(packetno);
}

const meshtastic_XModem &XModemAdapter::getForPhone() const
{
    return xmodemStore;
}

void XModemAdapter::resetForPhone()
{
    xmodemStore = meshtastic_XModem_init_zero;
}

void XModemAdapter::handlePacket(meshtastic_XModem xmodemPacket)
{
    switch (xmodemPacket.control) {
    case meshtastic_XModem_Control_SOH:
    case meshtastic_XModem_Control_STX:
        if (xmodemPacket.seq == 0 && isReceiving && packetno != 0 && !acceptedWrappedSeq0) {
            // A new transfer while one is in progress: the old one was interrupted (its client is gone). Abandon it,
            // or every new transfer would be refused until a reboot. (Packet 0 is data only when the 16-bit packet
            // number has wrapped, after 8 MB: packetno is then 0, or 1 for a retry of that packet.)
            // A start the next step would refuse leaves the transfer in progress alone
            char next[sizeof(filename)];
            strncpy(next, (const char *)xmodemPacket.buffer.bytes, sizeof(next) - 1);
            next[sizeof(next) - 1] = '\0';
            if (!isValidFilename(next)) {
                LOG_WARN("XModem: rejecting unsafe filename");
                sendControl(meshtastic_XModem_Control_NAK);
                break;
            }
            LOG_WARN("XModem: abandon the interrupted transfer of %s", filename);
            bool removed = true;
#if HAS_FONTPACKS
            if (isReceivingPack) {
                graphics::FontPacks::abortReceive();
                isReceivingPack = false;
            } else
#endif
            {
                spiLock->lock();
                file.close();
                removed = FSCom.remove(filename);
                spiLock->unlock();
            }
            isReceiving = false;
            if (!removed) {
                // The partial file stays: the new transfer is refused, and the client can try again
                LOG_ERROR("XModem: can't remove the partial file %s", filename);
                sendControl(meshtastic_XModem_Control_NAK);
                break;
            }
        }
        if ((xmodemPacket.seq == 0) && !isReceiving && !isTransmitting) {
            // NULL packet has the destination filename
#if HAS_FONTPACKS
            packResult = PACK_NONE;
#endif
            strncpy(filename, (const char *)xmodemPacket.buffer.bytes, sizeof(filename) - 1);
            filename[sizeof(filename) - 1] = '\0';

            // The filename is attacker-controlled; refuse a ".." that could write/read/delete
            // outside the filesystem root (real host paths on the posix daemon).
            if (!isValidFilename(filename)) {
                LOG_WARN("XModem: rejecting unsafe filename");
                sendControl(meshtastic_XModem_Control_NAK);
                break;
            }
#if HAS_FONTPACKS
            // The pack folder takes packs and the stroke dictionary, by their plain names: "/fonts//x.mfp" would reach
            // the same file without the pack checks
            if (graphics::FontPacks::isInFontDir(filename) && !graphics::FontPacks::isInstallPath(filename)) {
                LOG_WARN("XModem: %s is not a font pack name", filename);
                sendControl(meshtastic_XModem_Control_NAK);
                break;
            }
#endif

#if HAS_FONTPACKS
            // A font pack, or the stroke dictionary, goes to FontPacks: a partial file or a flash slot, checked and installed at
            // the end
            if (xmodemPacket.control == meshtastic_XModem_Control_SOH && graphics::FontPacks::isInstallPath(filename)) {
                if (graphics::FontPacks::beginReceive(filename)) {
                    sendControl(meshtastic_XModem_Control_ACK);
                    isReceiving = true;
                    isReceivingPack = true;
                    packetno = 1;
                    acceptedWrappedSeq0 = false;
                } else {
                    sendControl(meshtastic_XModem_Control_NAK);
                }
                break;
            }
#endif
            if (xmodemPacket.control == meshtastic_XModem_Control_SOH) { // Receive this file and put to Flash
                // FILE_O_WRITE on Adafruit_LittleFS is append, not truncate - remove first.
                spiLock->lock();
                if (FSCom.exists(filename))
                    FSCom.remove(filename);
                file = FSCom.open(filename, FILE_O_WRITE);
                spiLock->unlock();
                if (file) {
                    LOG_INFO("XModem: receiving %s", filename);
                    sendControl(meshtastic_XModem_Control_ACK);
                    isReceiving = true;
                    packetno = 1;
                    acceptedWrappedSeq0 = false;
                    break;
                }
                LOG_WARN("XModem: open(%s, WRITE) failed", filename);
                sendControl(meshtastic_XModem_Control_NAK);
                isReceiving = false;
                break;
            } else { // Transmit this file from Flash
                LOG_INFO("XModem: Transmit file %s", filename);
                spiLock->lock();
                file = FSCom.open(filename, FILE_O_READ);
                spiLock->unlock();
                if (file) {
                    packetno = 1;
                    isTransmitting = true;
                    xmodemStore = meshtastic_XModem_init_zero;
                    xmodemStore.control = meshtastic_XModem_Control_SOH;
                    xmodemStore.seq = packetno;
                    spiLock->lock();
                    xmodemStore.buffer.size = file.read(xmodemStore.buffer.bytes, sizeof(meshtastic_XModem_buffer_t::bytes));
                    spiLock->unlock();
                    xmodemStore.crc16 = crc16_ccitt(xmodemStore.buffer.bytes, xmodemStore.buffer.size);
                    LOG_DEBUG("XModem: STX Notify Send packet %d, %d Bytes", packetno, xmodemStore.buffer.size);
                    if (xmodemStore.buffer.size < sizeof(meshtastic_XModem_buffer_t::bytes)) {
                        isEOT = true;
                        // send EOT on next Ack
                    }
                    packetReady.notifyObservers(packetno);
                    break;
                }
                sendControl(meshtastic_XModem_Control_NAK);
                isTransmitting = false;
                break;
            }
        } else {
            if (isReceiving) {
                // normal file data packet
                if ((xmodemPacket.seq == packetno) &&
                    check(xmodemPacket.buffer.bytes, xmodemPacket.buffer.size, xmodemPacket.crc16)) {
                    // valid packet
#if HAS_FONTPACKS
                    if (isReceivingPack) {
                        if (!graphics::FontPacks::receive(xmodemPacket.buffer.bytes, xmodemPacket.buffer.size)) {
                            graphics::FontPacks::abortReceive();
                            isReceivingPack = false;
                            isReceiving = false;
                            sendControl(meshtastic_XModem_Control_CAN);
                            break;
                        }
                        sendControl(meshtastic_XModem_Control_ACK);
                        acceptedWrappedSeq0 = (xmodemPacket.seq == 0);
                        packetno++;
                        break;
                    }
#endif
                    spiLock->lock();
                    size_t written = file.write(xmodemPacket.buffer.bytes, xmodemPacket.buffer.size);
                    spiLock->unlock();
                    if (written != xmodemPacket.buffer.size) {
                        LOG_WARN("XModem: short write seq=%d expected=%d wrote=%d (LittleFS partition full?)",
                                 (int)xmodemPacket.seq, (int)xmodemPacket.buffer.size, (int)written);
                    }
                    sendControl(meshtastic_XModem_Control_ACK);
                    acceptedWrappedSeq0 = (xmodemPacket.seq == 0);
                    packetno++;
                    break;
                }
                // invalid packet
                sendControl(meshtastic_XModem_Control_NAK);
                break;
            } else if (isTransmitting) {
                // just received something weird.
                sendControl(meshtastic_XModem_Control_CAN);
                spiLock->lock();
                file.close();
                spiLock->unlock();
                isTransmitting = false;
                break;
            }
        }
        break;
    case meshtastic_XModem_Control_EOT:
        // End of transmission
#if HAS_FONTPACKS
        if (isReceivingPack) {
            // The pack is checked and installed (in place of the one in use) before the transfer is acknowledged
            isReceivingPack = false;
            isReceiving = false;
            packResult = graphics::FontPacks::endReceive() ? PACK_INSTALLED : PACK_REJECTED;
        }
        if (packResult != PACK_NONE) {
            sendControl(packResult == PACK_INSTALLED ? meshtastic_XModem_Control_ACK : meshtastic_XModem_Control_NAK);
            break;
        }
#endif
        sendControl(meshtastic_XModem_Control_ACK);
        spiLock->lock();
        file.flush();
        file.close();
        spiLock->unlock();
        isReceiving = false;
        break;
    case meshtastic_XModem_Control_CAN:
        // Cancel transmission and remove file
#if HAS_FONTPACKS
        packResult = PACK_NONE;
        if (isReceivingPack) {
            graphics::FontPacks::abortReceive();
            isReceivingPack = false;
            isReceiving = false;
            sendControl(meshtastic_XModem_Control_ACK);
            break;
        }
        // No transfer to a pack's name in progress (a repeated CAN, a CAN after the pack was refused): the file of that
        // name is the installed pack, which stays
        if (!isReceiving && graphics::FontPacks::isInstallPath(filename)) {
            sendControl(meshtastic_XModem_Control_ACK);
            break;
        }
#endif
        sendControl(meshtastic_XModem_Control_ACK);
        spiLock->lock();
        file.flush();
        file.close();

        FSCom.remove(filename);
        spiLock->unlock();
        isReceiving = false;
        break;
    case meshtastic_XModem_Control_ACK:
        // Acknowledge Send the next packet
        if (isTransmitting) {
            if (isEOT) {
                sendControl(meshtastic_XModem_Control_EOT);
                spiLock->lock();
                file.close();
                spiLock->unlock();
                LOG_INFO("XModem: Finished send file %s", filename);
                isTransmitting = false;
                isEOT = false;
                break;
            }
            retrans = MAXRETRANS; // reset retransmit counter
            packetno++;
            xmodemStore = meshtastic_XModem_init_zero;
            xmodemStore.control = meshtastic_XModem_Control_SOH;
            xmodemStore.seq = packetno;
            spiLock->lock();
            xmodemStore.buffer.size = file.read(xmodemStore.buffer.bytes, sizeof(meshtastic_XModem_buffer_t::bytes));
            spiLock->unlock();
            xmodemStore.crc16 = crc16_ccitt(xmodemStore.buffer.bytes, xmodemStore.buffer.size);
            LOG_DEBUG("XModem: ACK Notify Send packet %d, %d Bytes", packetno, xmodemStore.buffer.size);
            if (xmodemStore.buffer.size < sizeof(meshtastic_XModem_buffer_t::bytes)) {
                isEOT = true;
                // send EOT on next Ack
            }
            packetReady.notifyObservers(packetno);
        } else {
            // just received something weird.
            sendControl(meshtastic_XModem_Control_CAN);
        }
        break;
    case meshtastic_XModem_Control_NAK:
        // Negative acknowledge. Send the same buffer again
        if (isTransmitting) {
            if (--retrans <= 0) {
                sendControl(meshtastic_XModem_Control_CAN);
                spiLock->lock();
                file.close();
                spiLock->unlock();
                LOG_INFO("XModem: Retransmit timeout, cancel file %s", filename);
                isTransmitting = false;
                break;
            }
            xmodemStore = meshtastic_XModem_init_zero;
            xmodemStore.control = meshtastic_XModem_Control_SOH;
            xmodemStore.seq = packetno;
            spiLock->lock();
            file.seek((packetno - 1) * sizeof(meshtastic_XModem_buffer_t::bytes));

            xmodemStore.buffer.size = file.read(xmodemStore.buffer.bytes, sizeof(meshtastic_XModem_buffer_t::bytes));
            spiLock->unlock();
            xmodemStore.crc16 = crc16_ccitt(xmodemStore.buffer.bytes, xmodemStore.buffer.size);
            LOG_DEBUG("XModem: NAK Notify Send packet %d, %d Bytes", packetno, xmodemStore.buffer.size);
            if (xmodemStore.buffer.size < sizeof(meshtastic_XModem_buffer_t::bytes)) {
                isEOT = true;
                // send EOT on next Ack
            }
            packetReady.notifyObservers(packetno);
        } else {
            // just received something weird.
            sendControl(meshtastic_XModem_Control_CAN);
        }
        break;
    default:
        // Unknown control character
        break;
    }
}
#endif
