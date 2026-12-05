#ifndef __MSG_TRAITS_HPP__
#define __MSG_TRAITS_HPP__

#include <functional>

#include "msg_method.hpp"
#include "msg_proto.hpp"

namespace Rv1106 {
    namespace Proto {
        using json = nlohmann::json;

        typedef json (*OnMethod)(const json&);
        inline json NoMethod(const json& req) { return json::object(); }

        template <typename T>
        struct Traits;

#define TRAITS_DEF(_method, _onMethod)                                                                                 \
    struct _Traits##_method                                                                                            \
    {                                                                                                                  \
        static constexpr uint     method   = 0x##_method;                                                              \
        static constexpr OnMethod onMethod = &_onMethod;                                                               \
    };

        TRAITS_DEF(0000, Method::_0000_Broadcast)
        TRAITS_DEF(0100, NoMethod)  //!< actively report
        TRAITS_DEF(0101, NoMethod)  //!< actively report
        TRAITS_DEF(0200, Method::_0200_OnQuery)
        TRAITS_DEF(0201, Method::_0201_SetRect)
        TRAITS_DEF(0202, Method::_0202_ResetCnt)
        TRAITS_DEF(0203, Method::_0203_SetBox)
        TRAITS_DEF(0204, Method::_0204_Identify)
        TRAITS_DEF(0205, Method::_0205_EnableImg)
        TRAITS_DEF(0206, Method::_0206_EnableLed)
        TRAITS_DEF(0207, Method::_0207_EnableBox)
        TRAITS_DEF(0208, Method::_0208_EnableRtmp)
        TRAITS_DEF(0209, Method::_0209_SetInOut)
        TRAITS_DEF(0210, Method::_0210_AdbEnable)
        TRAITS_DEF(0211, Method::_0211_EnableCameraScan)
        TRAITS_DEF(0212, NoMethod)  //!< actively report
        TRAITS_DEF(0213, Method::_0213_QueryCameraScanResult)
        TRAITS_DEF(0214, Method::_0214_CameraScanConfig)
        TRAITS_DEF(0215, Method::_0215_TimeConsumptionReport)  //!< actively report
        TRAITS_DEF(0216, Method::_0216_ByteTrackReport)        //!< actively report
        TRAITS_DEF(0218, Method::_0218_OnReboot)               //!< TRAITS_DEF(0219, Method::_0219_OnFullConfigPush)
        TRAITS_DEF(0219, Method::_0219_OnFullConfigPush)
        TRAITS_DEF(0220, Method::_0220_SetHexValidHours)
        TRAITS_DEF(0221, Method::_0221_SetInEgOut)
        TRAITS_DEF(0222, Method::_0222_SetRoomName)
        TRAITS_DEF(0223, Method::_0223_SetOfflineAutoReboot)
        TRAITS_DEF(0224, Method::_0224_QueryRebootTime)
        TRAITS_DEF(0225, Method::_0225_Capture)
        TRAITS_DEF(0226, Method::_0226_SetDailyReboot)
        TRAITS_DEF(0227, Method::_0227_SetMqttInOutReport)
        TRAITS_DEF(0228, Method::_0228_QueryCallRecords)
        TRAITS_DEF(0229, Method::_0229_SetOcclusion)
        TRAITS_DEF(0230, Method::_0230_QueryOcclusionStatus)
        TRAITS_DEF(0231, Method::_0231_SetNetPath)
        // 0x0234 查询指示模式、0x0235 设置指示模式已撤销，不再注册。号保留，不要另作他用。
        TRAITS_DEF(0300, Method::_0300_OnOta)
        TRAITS_DEF(0400, Method::_0400_OnBindReq)
        TRAITS_DEF(0401, Method::_0401_OnUnBindReq)
        TRAITS_DEF(0500, Method::_0500_OnWifiSetReq)
        TRAITS_DEF(0502, Method::_0502_OnApSetReq)
        TRAITS_DEF(0600, Method::_0600_OnSetClIpReq)
        TRAITS_DEF(0700, Method::_0700_OnTransparent)
        TRAITS_DEF(0701, NoMethod)  //!< actively report
        TRAITS_DEF(0710, NoMethod)  //!< actively report: 遮挡检测上报
        TRAITS_DEF(1100, NoMethod)  //!< will / cloud connect state

#define TEMPLATE_SPEC(_class, _method)                                                                                 \
    template <>                                                                                                        \
    struct Traits<_class> : _Traits##_method                                                                           \
    {                                                                                                                  \
    };

        TEMPLATE_SPEC(_0000_Broadcast, 0000)
        TEMPLATE_SPEC(_0000_BroadcastRsp, 0000)
        TEMPLATE_SPEC(_0100_ReportOnConnect, 0100)
        TEMPLATE_SPEC(_0101_ReportOnChange, 0101)
        TEMPLATE_SPEC(_0200_QueryRsp, 0200)
        TEMPLATE_SPEC(_0200_QueryReq, 0200)
        TEMPLATE_SPEC(_0201_SetRectReq, 0201)
        TEMPLATE_SPEC(_0201_SetRectRsp, 0201)
        TEMPLATE_SPEC(_0202_ResetCntReq, 0202)
        TEMPLATE_SPEC(_0202_ResetCntRsp, 0202)
        TEMPLATE_SPEC(_0203_SetBoxReq, 0203)
        TEMPLATE_SPEC(_0203_SetBoxRsp, 0203)
        TEMPLATE_SPEC(_0204_IdentifyReq, 0204)
        TEMPLATE_SPEC(_0204_IdentifyRsp, 0204)
        TEMPLATE_SPEC(_0205_EnableImgReq, 0205)
        TEMPLATE_SPEC(_0205_EnableImgRsp, 0205)
        TEMPLATE_SPEC(_0206_EnableLedReq, 0206)
        TEMPLATE_SPEC(_0206_EnableLedRsp, 0206)
        TEMPLATE_SPEC(_0207_EnableBoxReq, 0207)
        TEMPLATE_SPEC(_0207_EnableBoxRsp, 0207)
        TEMPLATE_SPEC(_0208_EnableRtmpReq, 0208)
        TEMPLATE_SPEC(_0208_EnableRtmpRsp, 0208)
        TEMPLATE_SPEC(_0209_SetInOutReq, 0209)
        TEMPLATE_SPEC(_0209_SetInOutRsp, 0209)
        TEMPLATE_SPEC(_0210_AdbEnableReq, 0210)
        TEMPLATE_SPEC(_0210_AdbEnableRsp, 0210)
        TEMPLATE_SPEC(_0211_EnableCameraScanReq, 0211)
        TEMPLATE_SPEC(_0211_EnableCameraScanRsp, 0211)
        TEMPLATE_SPEC(_0212_CameraScanReportRsp, 0212)
        TEMPLATE_SPEC(_0213_QueryCameraScanResultReq, 0213)
        TEMPLATE_SPEC(_0213_QueryCameraScanResultRsp, 0213)
        TEMPLATE_SPEC(_0214_CameraScanConfigReq, 0214)
        TEMPLATE_SPEC(_0214_CameraScanConfigRsp, 0214)
        TEMPLATE_SPEC(_0215_TimeConsumptionReport, 0215)  //!< actively report
        TEMPLATE_SPEC(_0216_ByteTrackReport, 0216)        //!< actively report
        TEMPLATE_SPEC(_0218_RebootReq, 0218)              //!< TEMPLATE_SPEC(_0218_RebootRsp, 0218)
        TEMPLATE_SPEC(_0218_RebootRsp, 0218)
        TEMPLATE_SPEC(_0219_FullConfigPushReq, 0219)
        TEMPLATE_SPEC(_0219_FullConfigPushRsp, 0219)
        TEMPLATE_SPEC(_0220_SetHexValidHoursReq, 0220)
        TEMPLATE_SPEC(_0220_SetHexValidHoursRsp, 0220)
        TEMPLATE_SPEC(_0221_SetInEgOutReq, 0221)
        TEMPLATE_SPEC(_0221_SetInEgOutRsp, 0221)
        TEMPLATE_SPEC(_0222_SetRoomNameReq, 0222)
        TEMPLATE_SPEC(_0222_SetRoomNameRsp, 0222)
        TEMPLATE_SPEC(_0223_SetOfflineAutoRebootReq, 0223)
        TEMPLATE_SPEC(_0223_SetOfflineAutoRebootRsp, 0223)
        TEMPLATE_SPEC(_0224_QueryRebootTimeReq, 0224)
        TEMPLATE_SPEC(_0224_QueryRebootTimeRsp, 0224)
        TEMPLATE_SPEC(_0225_CaptureReq, 0225)
        TEMPLATE_SPEC(_0225_CaptureRsp, 0225)
        TEMPLATE_SPEC(_0226_SetDailyRebootReq, 0226)
        TEMPLATE_SPEC(_0226_SetDailyRebootRsp, 0226)
        TEMPLATE_SPEC(_0227_SetMqttInOutReportReq, 0227)
        TEMPLATE_SPEC(_0227_SetMqttInOutReportRsp, 0227)
        TEMPLATE_SPEC(_0228_QueryCallRecordsReq, 0228)
        TEMPLATE_SPEC(_0228_QueryCallRecordsRsp, 0228)
        TEMPLATE_SPEC(_0229_SetOcclusionReq, 0229)
        TEMPLATE_SPEC(_0229_SetOcclusionRsp, 0229)
        TEMPLATE_SPEC(_0230_QueryOcclusionStatusReq, 0230)
        TEMPLATE_SPEC(_0230_QueryOcclusionStatusRsp, 0230)
        TEMPLATE_SPEC(_0231_SetNetPathReq, 0231)
        TEMPLATE_SPEC(_0231_SetNetPathRsp, 0231)
        TEMPLATE_SPEC(_0300_OTAReq, 0300)
        TEMPLATE_SPEC(_0300_OTARsp, 0300)
        TEMPLATE_SPEC(_0400_BindReq, 0400)
        TEMPLATE_SPEC(_0400_BindRsp, 0400)
        TEMPLATE_SPEC(_0401_UnBindReq, 0401)
        TEMPLATE_SPEC(_0401_UnBindRsp, 0401)
        TEMPLATE_SPEC(_0500_WifiSetReq, 0500)
        TEMPLATE_SPEC(_0500_WifiSetRsp, 0500)
        TEMPLATE_SPEC(_0502_ApSetReq, 0502)
        TEMPLATE_SPEC(_0502_ApSetRsp, 0502)
        TEMPLATE_SPEC(_0600_SetClIpReq, 0600)
        TEMPLATE_SPEC(_0600_SetClIpRsp, 0600)
        TEMPLATE_SPEC(_0700_TransparentReq, 0700)
        TEMPLATE_SPEC(_0701_TransparentReport, 0701)
        TEMPLATE_SPEC(_0710_OcclusionReport, 0710)
        TEMPLATE_SPEC(_1100_CloudConnectState, 1100)

        template <typename _Proto>
        inline constexpr uint method_v = Rv1106::Proto::Traits<_Proto>::method;

        template <typename _Proto>
        inline constexpr OnMethod onMethod_v = Rv1106::Proto::Traits<_Proto>::onMethod;
    }  // namespace Proto
}  // namespace Rv1106

#endif
