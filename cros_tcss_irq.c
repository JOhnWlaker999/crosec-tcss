/*
 * cros_tcss_irq.c — Interrupt & Event Handling
 *
 * Implements:
 *   1. ACPI Notify registration via GUID_ACPI_INTERFACE_STANDARD2
 *   2. MKBP event FIFO draining (EC_CMD_GET_NEXT_EVENT)
 *   3. Host Event B fallback checking (EC_CMD_HOST_EVENT_GET_B)
 *   4. Port update orchestration (DISCONNECT -> SAFE_MODE -> CONNECT/ALT_MODE)
 *   5. Watchdog fallback timer for systems without ACPI notification
 *
 * Copyright (c) 2026. Licensed under the MIT License.
 */

#include <ntddk.h>
#include <wdf.h>
#include <acpiioct.h>
#include <initguid.h>
#include <wdmguid.h>
#include "cros_tcss_hw.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, CrosTcss_RegisterAcpiNotify)
#pragma alloc_text(PAGE, CrosTcss_UnregisterAcpiNotify)
#pragma alloc_text(PAGE, CrosTcss_ProcessPortUpdate)
#pragma alloc_text(PAGE, CrosTcss_ProcessAllPorts)
#endif

/* =========================================================================
 * Internal: ACPI Notification Callback
 *
 * Called by ACPI.sys when the EC ACPI device sends Notify(0x80).
 * We cannot do much at this IRQL, so queue a WDFWORKITEM.
 * ========================================================================= */

static VOID
CrosTcss_AcpiNotifyCallback(
    _In_ PVOID Context,
    _In_ ULONG NotifyValue
    )
{
    PDEVICE_CONTEXT devCtx = (PDEVICE_CONTEXT)Context;

    KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL,
        "CrosTcssMux: ACPI Notify received (value=0x%02X)\n", NotifyValue));

    if (NotifyValue != 0x80) {
        /* Not our event; only EC mux changes use Notify 0x80 */
        return;
    }

    /* Atomically mark work item as queued to prevent flooding */
    if (InterlockedCompareExchange(&devCtx->EventWorkItemQueued, 1, 0) == 0) {
        WdfWorkItemEnqueue(devCtx->EventWorkItem);
    }
}

/* =========================================================================
 * Internal: Event Work Item Callback
 *
 * Runs at PASSIVE_LEVEL. Drains the EC's MKBP event FIFO, checks
 * Host Event B for USB-C events, and processes any port changes.
 * ========================================================================= */

EVT_WDF_WORKITEM CrosTcss_EvtEventWorkItem;

VOID
CrosTcss_EvtEventWorkItem(
    _In_ WDFWORKITEM WorkItem
    )
{
    PDEVICE_CONTEXT devCtx;
    PAGED_CODE();

    devCtx = GetDeviceContext(WdfWorkItemGetParentObject(WorkItem));

    if (!devCtx->D0Active || InterlockedCompareExchange(&devCtx->ShuttingDown, 0, 0) != 0) {
        InterlockedExchange(&devCtx->EventWorkItemQueued, 0);
        return;
    }

    /* v3.3.0: Directly query EC_CMD_USB_PD_MUX_INFO per port without sending
     * redundant GET_NEXT_EVENT (0x0067) / HOST_EVENT_GET_B (0x0087) commands
     * that crosec.sys already drains — eliminates LPC EC race collisions. */
    UNREFERENCED_PARAMETER(anyPortChanged);
    UNREFERENCED_PARAMETER(devCtx);
}
#endif

#if 0 /* Legacy Phase 1 & 2 disabled in v3.3.0 to eliminate EC contention */
static VOID CrosTcss_UnusedLegacyDrain(PDEVICE_CONTEXT devCtx) {
    NTSTATUS status;
    BOOLEAN anyPortChanged = FALSE;

    /* ---- Phase 1: Drain MKBP Event FIFO ---- */
    {
        UINT8 eventData[64];
        UINT16 actualLen = 0;
        UINT32 drainCount = 0;
        const UINT32 maxDrain = 32;  /* Safety limit */

        while (drainCount < maxDrain && InterlockedCompareExchange(&devCtx->ShuttingDown, 0, 0) == 0) {
            RtlZeroMemory(eventData, sizeof(eventData));
            status = CrosTcss_EcSendCommand(
                EC_CMD_GET_NEXT_EVENT,
                0,     /* version */
                NULL,  /* no request data */
                0,
                eventData,
                sizeof(eventData),
                &actualLen);

            if (!NT_SUCCESS(status)) {
                /* EC returned error — FIFO is empty or command failed */
                break;
            }

            if (actualLen == 0) {
                break;
            }

            /* First byte is event type */
            UINT8 eventType = eventData[0];

            KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL,
                "CrosTcssMux: MKBP event type=0x%02X\n", eventType));

            if (eventType == EC_MKBP_EVENT_PD_MCU) {
                anyPortChanged = TRUE;
            } else if (eventType == EC_MKBP_EVENT_NONE) {
                break;
            }

            drainCount++;
        }

        if (drainCount >= maxDrain) {
            KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_WARNING_LEVEL,
                "CrosTcssMux: MKBP drain hit safety limit (%d events)\n",
                maxDrain));
        }
    }

    /* ---- Phase 2: Check Host Event B for USB-C events ---- */
    {
        UINT32 hostEventB = 0;
        UINT16 actualLen = 0;

        status = CrosTcss_EcSendCommand(
            EC_CMD_HOST_EVENT_GET_B,
            0,
            NULL, 0,
            &hostEventB, sizeof(hostEventB),
            &actualLen);

        if (NT_SUCCESS(status) && actualLen >= sizeof(UINT32)) {
            if (hostEventB & (EC_HOST_EVENT_PD_MCU | EC_HOST_EVENT_USB_MUX)) {
                KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL,
                    "CrosTcssMux: Host Event B indicates USB-C change "
                    "(events=0x%08X)\n", hostEventB));
                anyPortChanged = TRUE;
            }
        }
    }

    /* ---- Phase 3: Always update and synchronize all ports ----
     * We don't rely solely on MKBP or Host Event B flags because crosec.sys
     * (the main ChromeOS EC driver) often drains or clears EC events before
     * this driver can observe them. CrosTcss_ProcessPortUpdate queries the EC
     * and returns immediately if nothing changed, ensuring reliable hotplug
     * with minimal CPU overhead. */
    CrosTcss_ProcessAllPorts(devCtx);

    /* Clear the queued flag so we can accept new events */
    InterlockedExchange(&devCtx->EventWorkItemQueued, 0);
}

/* =========================================================================
 * Internal: Watchdog Timer Callback
 *
 * Runs every 2000ms as a sanity check. Polls Host Event B to catch
 * USB-C changes that might be missed if ACPI notification routing is
 * absent or broken in the DSDT.
 * ========================================================================= */

EVT_WDF_TIMER CrosTcss_EvtWatchdogTimer;

VOID
CrosTcss_EvtWatchdogTimer(
    _In_ WDFTIMER Timer
    )
{
    PDEVICE_CONTEXT devCtx;

    devCtx = GetDeviceContext(WdfTimerGetParentObject(Timer));

    if (!devCtx->D0Active) {
        return;
    }

    /* Trigger the event work item to poll for changes */
    if (InterlockedCompareExchange(&devCtx->EventWorkItemQueued, 1, 0) == 0) {
        WdfWorkItemEnqueue(devCtx->EventWorkItem);
    }
}

/* =========================================================================
 * CrosTcss_ProcessPortUpdate — Handle a mux state change on a single port
 *
 * Implements the full PMC crossbar programming sequence:
 *   1. Query EC for current mux state
 *   2. If disconnected: send PMC_USB_DISCONNECT
 *   3. If safe mode: send PMC_USB_SAFE_MODE
 *   4. If connected with mode: CONNECT -> SAFE_MODE -> ALT_MODE/CONNECT
 *   5. Handle DP HPD separately if only HPD changed
 *
 * This function must be called at PASSIVE_LEVEL.
 * ========================================================================= */

/* Helper: send 2-byte Linux intel_pmc_mux.c message (CONNECT/DISCONNECT/SAFE_MODE) */
static NTSTATUS
CrosTcss_SendPmcUsbMsg(
    _In_ PDEVICE_CONTEXT DevCtx,
    _In_ PTCSS_PORT_STATE Port,
    _In_ UINT8 Usage
    )
{
    UINT8 msg[2];
    UINT8 resp[4] = {0};
    UINT8 ufp = (Port->DataRole == 0) ? 1 : 0;
    UINT8 ori = Port->Polarity ? 1 : 0;

    msg[0] = (UINT8)((Usage & 0x0F) | ((Port->USB3PortNumber & 0x0F) << PMC_USB_MSG_USB3_PORT_SHIFT));
    msg[1] = (UINT8)(((Port->USB2PortNumber & 0x0F) << PMC_USB_MSG_USB2_PORT_SHIFT) |
                     (ufp << PMC_USB_MSG_UFP_SHIFT) |
                     (ori << PMC_USB_MSG_ORI_HSL_SHIFT) |
                     (ori << PMC_USB_MSG_ORI_AUX_SHIFT));

    TCSS_LOG("Port %u SendPmcUsbMsg usage=%u usb2=%u usb3=%u ufp=%u ori=%u -> [%02X %02X]\n",
        Port->PortIndex, Usage, Port->USB2PortNumber, Port->USB3PortNumber,
        ufp, ori, msg[0], msg[1]);

    return CrosTcss_PmcSendIpcRaw(DevCtx, msg, sizeof(msg), resp);
}

/* Helper: send 8-byte Linux intel_pmc_mux.c DisplayPort Alt Mode message */
static NTSTATUS
CrosTcss_SendPmcDpAltMode(
    _In_ PDEVICE_CONTEXT DevCtx,
    _In_ PTCSS_PORT_STATE Port,
    _In_ UINT8 MuxState
    )
{
    PMC_ALTMODE_REQ req;
    UINT8 resp[4] = {0};
    UINT8 ufp = (Port->DataRole == 0) ? 1 : 0;
    UINT8 ori = Port->Polarity ? 1 : 0;
    UINT8 dpMode;

    /* Map EC DpPinMode to (TYPEC_DP_STATE_x - TYPEC_STATE_MODAL): C=2, D=3, E=4.
     * Note: D (2-lane DP + USB3) is the standard mode for USB-C HDMI+USB docks. */
    switch (Port->DpPinMode) {
    case 'C': dpMode = PMC_USB_ALTMODE_DP_PIN_C; break;
    case 'D': dpMode = PMC_USB_ALTMODE_DP_PIN_D; break;
    case 'E': dpMode = PMC_USB_ALTMODE_DP_PIN_E; break;
    default:
        dpMode = (MuxState & USB_PD_MUX_USB_ENABLED)
            ? PMC_USB_ALTMODE_DP_PIN_D
            : PMC_USB_ALTMODE_DP_PIN_C;
        break;
    }

    RtlZeroMemory(&req, sizeof(req));
    req.Usage = (UINT8)(PMC_USB_ALT_MODE | ((Port->USB3PortNumber & 0x0F) << PMC_USB_MSG_USB3_PORT_SHIFT));
    req.ModeType = (UINT8)((Port->USB2PortNumber & 0x0F) | (PMC_MODE_TYPE_DP << PMC_USB_MODE_TYPE_SHIFT));
    req.ModeId = 0;
    req.Reserved = 0;
    req.ModeData = ((UINT32)ori << PMC_USB_ALTMODE_ORI_SHIFT) |
                   ((UINT32)ufp << PMC_USB_ALTMODE_UFP_SHIFT) |
                   ((UINT32)dpMode << PMC_USB_ALTMODE_DP_MODE_SHIFT);

    TCSS_LOG("Port %u SendPmcDpAltMode usb2=%u usb3=%u ufp=%u ori=%u dpPin=%u dpMode=%u modeData=0x%08X\n",
        Port->PortIndex, Port->USB2PortNumber, Port->USB3PortNumber,
        ufp, ori, Port->DpPinMode, dpMode, req.ModeData);

    return CrosTcss_PmcSendIpcRaw(DevCtx, (const UINT8*)&req, (UINT8)sizeof(req), resp);
}

/* Helper: send 2-byte DP HPD message */
static NTSTATUS
CrosTcss_SendPmcDpHpd(
    _In_ PDEVICE_CONTEXT DevCtx,
    _In_ PTCSS_PORT_STATE Port,
    _In_ UINT8 MuxState
    )
{
    UINT8 msg[2] = {0, 0};
    UINT8 resp[4] = {0};

    msg[0] = (UINT8)(PMC_USB_DP_HPD | ((Port->USB3PortNumber & 0x0F) << PMC_USB_MSG_USB3_PORT_SHIFT));
    if (MuxState & USB_PD_MUX_HPD_IRQ) {
        msg[1] |= PMC_USB_DP_HPD_IRQ;
    }
    if (MuxState & USB_PD_MUX_HPD_LVL) {
        msg[1] |= PMC_USB_DP_HPD_LVL;
    }

    TCSS_LOG("Port %u SendPmcDpHpd mux=0x%02X -> [%02X %02X]\n",
        Port->PortIndex, MuxState, msg[0], msg[1]);

    return CrosTcss_PmcSendIpcRaw(DevCtx, msg, sizeof(msg), resp);
}

_Use_decl_annotations_
VOID
CrosTcss_ProcessPortUpdate(
    PDEVICE_CONTEXT DevCtx,
    UINT8 PortIndex
    )
{
    NTSTATUS status;
    PTCSS_PORT_STATE port;
    EC_USB_PD_MUX_INFO_REQUEST muxReq;
    EC_USB_PD_MUX_INFO_RESPONSE muxResp;
    EC_TYPEC_STATUS_REQUEST typecReq;
    EC_TYPEC_STATUS_RESPONSE typecResp;
    UINT8 newMuxState;
    UINT8 oldMuxState;
    LARGE_INTEGER delay;

    PAGED_CODE();

    if (InterlockedCompareExchange(&DevCtx->ShuttingDown, 0, 0) != 0) {
        return;
    }

    if (PortIndex >= DevCtx->PortCount) {
        return;
    }

    port = &DevCtx->Ports[PortIndex];

    /* Query current mux state from EC */
    muxReq.Port = PortIndex;
    RtlZeroMemory(&muxResp, sizeof(muxResp));
    status = CrosTcss_EcSendCommand(
        EC_CMD_USB_PD_MUX_INFO,
        0,
        &muxReq, sizeof(muxReq),
        &muxResp, sizeof(muxResp),
        NULL);

    if (!NT_SUCCESS(status)) {
        TCSS_LOG("Port %u EC_CMD_USB_PD_MUX_INFO failed (0x%08X)\n", PortIndex, status);
        return;
    }

    newMuxState = muxResp.Flags;
    oldMuxState = port->MuxState;

    if (newMuxState == oldMuxState && port->PmcConfigured) {
        return;
    }

    TCSS_LOG("Port %u mux changed: old=0x%02X -> new=0x%02X\n",
        PortIndex, oldMuxState, newMuxState);

    /* v3.3.0: Defer committing port->MuxState on disconnect until debounced */
    if (newMuxState != USB_PD_MUX_NONE) {
        port->MuxState = newMuxState;
    }

    /* Update Polarity / DataRole / DpPinMode from EC when connected */
    if (newMuxState != USB_PD_MUX_NONE) {
        static BOOLEAN s_TypecStatusUnsupported = FALSE;
        RtlZeroMemory(&typecResp, sizeof(typecResp));
        status = STATUS_NOT_SUPPORTED;
        if (!s_TypecStatusUnsupported) {
            typecReq.Port = PortIndex;
            status = CrosTcss_EcSendCommand(
                EC_CMD_TYPEC_STATUS,
                0,
                &typecReq, sizeof(typecReq),
                &typecResp, sizeof(typecResp),
                NULL);
            if (!NT_SUCCESS(status)) {
                s_TypecStatusUnsupported = TRUE;
                TCSS_LOG("EC_CMD_TYPEC_STATUS unsupported on this EC; using MUX_INFO fallback\n");
            }
        }
        if (NT_SUCCESS(status)) {
            port->Polarity = typecResp.Polarity;
            port->DataRole = typecResp.DataRole;
            port->DpPinMode = typecResp.DpPinMode;
            TCSS_LOG("Port %u TYPEC_STATUS: pol=%u role=%u dpPin=%u mux=0x%02X\n",
                PortIndex, typecResp.Polarity, typecResp.DataRole,
                typecResp.DpPinMode, typecResp.MuxState);
        } else {
            /* Fallback polarity from MUX_INFO flag */
            port->Polarity = (newMuxState & USB_PD_MUX_POLARITY_INVERTED) ? 1 : 0;
            port->DataRole = 1; /* DFP */
        }
    } else {
        port->Polarity = 0;
        port->DataRole = 1;
    }

    /* CASE 1: Disconnected (v3.3.0: 2x 250ms debounce protects active docks/HDMI) */
    if (newMuxState == USB_PD_MUX_NONE) {
        if (port->Connected) {
            UINT8 retry;
            BOOLEAN confirmedDisconnect = TRUE;

            for (retry = 0; retry < 2; retry++) {
                EC_USB_PD_MUX_INFO_RESPONSE verifyResp;
                NTSTATUS verifyStatus;

                if (InterlockedCompareExchange(&DevCtx->ShuttingDown, 0, 0) != 0) {
                    return;
                }

                delay.QuadPart = -2500000LL; /* 250ms */
                KeDelayExecutionThread(KernelMode, FALSE, &delay);

                RtlZeroMemory(&verifyResp, sizeof(verifyResp));
                verifyStatus = CrosTcss_EcSendCommand(
                    EC_CMD_USB_PD_MUX_INFO,
                    0,
                    &muxReq, sizeof(muxReq),
                    &verifyResp, sizeof(verifyResp),
                    NULL);

                if (!NT_SUCCESS(verifyStatus) || verifyResp.Flags != USB_PD_MUX_NONE) {
                    TCSS_LOG("Port %u transient 0x00 ignored (retry=%u status=0x%08X flags=0x%02X)\n",
                        PortIndex, retry + 1, verifyStatus, verifyResp.Flags);
                    confirmedDisconnect = FALSE;
                    break;
                }
            }

            if (!confirmedDisconnect) {
                /* Keep existing connection & PMC crossbar state intact */
                return;
            }
        }

        port->MuxState = USB_PD_MUX_NONE;
        if (port->Connected || !port->PmcConfigured) {
            status = CrosTcss_SendPmcUsbMsg(DevCtx, port, PMC_USB_DISCONNECT);
            port->Connected = FALSE;
            port->PmcConfigured = NT_SUCCESS(status) ? TRUE : FALSE;
        }
        return;
    }

    /* CASE 2: Safe mode only */
    if (newMuxState == USB_PD_MUX_SAFE_MODE) {
        status = CrosTcss_SendPmcUsbMsg(DevCtx, port, PMC_USB_SAFE_MODE);
        port->Connected = TRUE;
        port->PmcConfigured = NT_SUCCESS(status) ? TRUE : FALSE;
        return;
    }

    /* CASE 3: HPD-only change on established DP port */
    if ((oldMuxState & ~(USB_PD_MUX_HPD_IRQ | USB_PD_MUX_HPD_LVL)) ==
        (newMuxState & ~(USB_PD_MUX_HPD_IRQ | USB_PD_MUX_HPD_LVL)) &&
        port->PmcConfigured &&
        (newMuxState & USB_PD_MUX_DP_ENABLED)) {
        CrosTcss_SendPmcDpHpd(DevCtx, port, newMuxState);
        return;
    }

    /* CASE 4: Active USB / DP / TBT / USB4 connection */
    if (newMuxState & USB_PD_MUX_DP_ENABLED) {
        /* 1. Safe mode first so PMC transitions crossbar cleanly into DP Alt Mode */
        CrosTcss_SendPmcUsbMsg(DevCtx, port, PMC_USB_SAFE_MODE);
        delay.QuadPart = -10000LL; /* 1ms */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);

        /* 2. Send 8-byte Linux intel_pmc_mux.c DP Alt Mode command */
        status = CrosTcss_SendPmcDpAltMode(DevCtx, port, newMuxState);
        if (!NT_SUCCESS(status)) {
            TCSS_LOG("Port %u PMC DP ALT_MODE failed (0x%08X) — will retry\n", PortIndex, status);
            port->PmcConfigured = FALSE;
            port->MuxState = oldMuxState;
            return;
        }
        port->Connected = TRUE;
        port->PmcConfigured = TRUE;

        /* 3. Notify HPD if asserted */
        if (newMuxState & (USB_PD_MUX_HPD_LVL | USB_PD_MUX_HPD_IRQ)) {
            delay.QuadPart = -10000LL; /* 1ms */
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
            status = CrosTcss_SendPmcDpHpd(DevCtx, port, newMuxState);
            if (!NT_SUCCESS(status)) {
                TCSS_LOG("Port %u PMC DP_HPD failed (0x%08X) — will retry\n", PortIndex, status);
                port->PmcConfigured = FALSE;
            }
        }
        return;
    }

    /* USB-only connection: 2-byte CONNECT */
    status = CrosTcss_SendPmcUsbMsg(DevCtx, port, PMC_USB_CONNECT);
    if (!NT_SUCCESS(status)) {
        TCSS_LOG("Port %u PMC CONNECT failed (0x%08X) — will retry\n", PortIndex, status);
        port->PmcConfigured = FALSE;
        port->MuxState = oldMuxState;
        return;
    }

    port->Connected = TRUE;
    port->PmcConfigured = TRUE;
}

/* =========================================================================
 * CrosTcss_ProcessAllPorts — Iterate all discovered ports and update each
 * ========================================================================= */

_Use_decl_annotations_
VOID
CrosTcss_ProcessAllPorts(
    PDEVICE_CONTEXT DevCtx
    )
{
    PAGED_CODE();

    KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL,
        "CrosTcssMux: Processing all %d ports\n", DevCtx->PortCount));

    for (UINT8 i = 0; i < DevCtx->PortCount; i++) {
        if (InterlockedCompareExchange(&DevCtx->ShuttingDown, 0, 0) != 0) break;
        CrosTcss_ProcessPortUpdate(DevCtx, i);
    }
}

/* =========================================================================
 * CrosTcss_RegisterAcpiNotify — Register for ACPI Notify(0x80) from EC
 *
 * Uses GUID_ACPI_INTERFACE_STANDARD2 to register our notification callback
 * on the underlying ACPI PDO. This allows us to receive events from the
 * ChromeOS EC without requiring an interrupt resource.
 * ========================================================================= */


_Use_decl_annotations_
NTSTATUS
CrosTcss_RegisterAcpiNotify(
    PDEVICE_CONTEXT DevCtx
    )
{
    NTSTATUS status;
    WDFDEVICE device;

    PAGED_CODE();

    device = DevCtx->Device;

    /*
     * Register for ACPI notifications via a WMI-style approach:
     * Send IOCTL_ACPI_REGISTER_NOTIFY to the ACPI PDO.
     *
     * Alternatively, we can use the ACPI interface directly. For maximum
     * compatibility with ChromeOS EC DSDT layouts, we use a simplified
     * approach that registers via the ACPI evaluation interface.
     *
     * The actual notification registration is done by evaluating a
     * RegisterForDeviceNotifications method if the ACPI interface
     * is available, otherwise we fall back to the watchdog timer.
     */

    /* First, try to get the ACPI notification interface */
    {
        ACPI_INTERFACE_STANDARD2 acpiInterface;

        RtlZeroMemory(&acpiInterface, sizeof(acpiInterface));

        /*
         * Query GUID_ACPI_INTERFACE_STANDARD2 from the underlying PDO.
         * This gives us RegisterForDeviceNotifications /
         * UnregisterForDeviceNotifications function pointers.
         */
        status = WdfFdoQueryForInterface(
            device,
            &GUID_ACPI_INTERFACE_STANDARD2,
            (PINTERFACE)&acpiInterface,
            sizeof(ACPI_INTERFACE_STANDARD2),
            1,   /* version */
            NULL  /* interface-specific data */
            );

        if (NT_SUCCESS(status) &&
            acpiInterface.RegisterForDeviceNotifications != NULL) {

            status = acpiInterface.RegisterForDeviceNotifications(
                acpiInterface.Context,
                CrosTcss_AcpiNotifyCallback,
                DevCtx);

            if (NT_SUCCESS(status)) {
                DevCtx->AcpiNotifyRegistered = TRUE;
                DevCtx->AcpiNotifyHandle = acpiInterface.Context;
                KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL,
                    "CrosTcssMux: ACPI notification registered successfully\n"));
                return STATUS_SUCCESS;
            }

            KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_WARNING_LEVEL,
                "CrosTcssMux: ACPI RegisterForDeviceNotifications failed "
                "(0x%08X)\n", status));
        } else {
            KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_WARNING_LEVEL,
                "CrosTcssMux: ACPI interface not available (0x%08X) — "
                "relying on watchdog timer\n", status));
        }
    }

    /* Fall back to watchdog-only mode */
    DevCtx->AcpiNotifyRegistered = FALSE;
    return STATUS_SUCCESS;  /* Not fatal; watchdog will handle events */
}

/* =========================================================================
 * CrosTcss_UnregisterAcpiNotify — Remove the ACPI notification callback
 * ========================================================================= */

_Use_decl_annotations_
VOID
CrosTcss_UnregisterAcpiNotify(
    PDEVICE_CONTEXT DevCtx
    )
{
    NTSTATUS status;

    PAGED_CODE();

    if (!DevCtx->AcpiNotifyRegistered) {
        return;
    }

    /* Re-query the interface to get UnregisterForDeviceNotifications */
    {
        ACPI_INTERFACE_STANDARD2 acpiInterface;

        RtlZeroMemory(&acpiInterface, sizeof(acpiInterface));

        status = WdfFdoQueryForInterface(
            DevCtx->Device,
            &GUID_ACPI_INTERFACE_STANDARD2,
            (PINTERFACE)&acpiInterface,
            sizeof(ACPI_INTERFACE_STANDARD2),
            1,
            NULL);

        if (NT_SUCCESS(status) &&
            acpiInterface.UnregisterForDeviceNotifications != NULL) {

            acpiInterface.UnregisterForDeviceNotifications(
                acpiInterface.Context);

            KdPrintEx((DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL,
                "CrosTcssMux: ACPI notification unregistered\n"));
        }
    }

    DevCtx->AcpiNotifyRegistered = FALSE;
    DevCtx->AcpiNotifyHandle = NULL;
}
