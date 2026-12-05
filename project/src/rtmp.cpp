#include <arpa/inet.h>
#include <iostream>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "rtmp.h"

// 全局变量，存储SPS/PPS
extern unsigned char g_sps_data[1024];
extern int           g_sps_size;
extern unsigned char g_pps_data[1024];
extern int           g_pps_size;
extern int           g_sps_pps_sent;

// ==================== FLV Tag构建函数 ====================

/**
 * 构建FLV文件头（9字节）
 */
void build_flv_header(unsigned char* header)
{
    header[0] = 'F';
    header[1] = 'L';
    header[2] = 'V';
    header[3] = 0x01;  // Version 1
    header[4] = 0x01;  // Flags: bit0=1有视频, bit2=1有音频(0), 纯视频填0x01
    header[5] = 0x00;  // DataOffset
    header[6] = 0x00;
    header[7] = 0x00;
    header[8] = 0x09;  // Header Size = 9
}

/**
 * 构建FLV Tag Header（11字节）
 * @param tag_type Tag类型 (8=音频, 9=视频, 18=脚本)
 * @param data_size Tag Data大小
 * @param timestamp 时间戳（毫秒）
 * @param header 输出的11字节header
 */
void build_tag_header(int tag_type, int data_size, int64_t timestamp, unsigned char* header)
{
    header[0] = tag_type & 0xFF;

    // DataSize (3字节, 大端)
    header[1] = (data_size >> 16) & 0xFF;
    header[2] = (data_size >> 8) & 0xFF;
    header[3] = data_size & 0xFF;

    // Timestamp (3字节, 大端, 低24位)
    header[4] = (timestamp >> 16) & 0xFF;
    header[5] = (timestamp >> 8) & 0xFF;
    header[6] = timestamp & 0xFF;

    // TimestampExtended (1字节, 高8位)
    header[7] = (timestamp >> 24) & 0xFF;

    // StreamID (3字节, 固定为0)
    header[8]  = 0x00;
    header[9]  = 0x00;
    header[10] = 0x00;
}

/**
 * 构建AVCDecoderConfigurationRecord (SPS/PPS序列头)
 * @param sps_data SPS数据
 * @param sps_size SPS大小
 * @param pps_data PPS数据
 * @param pps_size PPS大小
 * @param output 输出缓冲区
 * @return 配置记录的大小
 */
int build_avc_config_record(unsigned char* sps_data,
                            int            sps_size,
                            unsigned char* pps_data,
                            int            pps_size,
                            unsigned char* output)
{
    int offset = 0;

    // configurationVersion
    output[offset++] = 0x01;

    // AVCProfileIndication (从SPS第1字节取)
    output[offset++] = sps_data[1];

    // profile_compatibility (从SPS第2字节取)
    output[offset++] = sps_data[2];

    // AVCLevelIndication (从SPS第3字节取)
    output[offset++] = sps_data[3];

    // lengthSizeMinusOne: 4字节长度 (0xFF = 4字节长度)
    output[offset++] = 0xFF;

    // numOfSequenceParameterSets (高3位为1, 低5位表示SPS数量)
    output[offset++] = 0xE1;  // 1个SPS

    // SPS长度 (2字节, 大端)
    output[offset++] = (sps_size >> 8) & 0xFF;
    output[offset++] = sps_size & 0xFF;

    // SPS数据
    memcpy(output + offset, sps_data, sps_size);
    offset += sps_size;

    // numOfPictureParameterSets
    output[offset++] = 0x01;  // 1个PPS

    // PPS长度 (2字节, 大端)
    output[offset++] = (pps_size >> 8) & 0xFF;
    output[offset++] = pps_size & 0xFF;

    // PPS数据
    memcpy(output + offset, pps_data, pps_size);
    offset += pps_size;

    return offset;
}

/**
 * 构建视频Tag Data (AVC序列头)
 * @param config_record AVCDecoderConfigurationRecord
 * @param config_size 配置记录大小
 * @param output 输出缓冲区
 * @return Tag Data大小
 */
int build_video_sequence_header(unsigned char* config_record, int config_size, unsigned char* output)
{
    int offset = 0;

    // FrameType(4bit) + CodecID(4bit): 0x17 = 关键帧 + AVC
    output[offset++] = 0x17;

    // AVCPacketType: 0 = 序列头
    output[offset++] = AVC_PACKET_SEQUENCE_HEADER;

    // CompositionTime: 3字节, 0
    output[offset++] = 0x00;
    output[offset++] = 0x00;
    output[offset++] = 0x00;

    // AVCDecoderConfigurationRecord
    memcpy(output + offset, config_record, config_size);
    offset += config_size;

    return offset;
}

/**
 * 构建视频Tag Data (NALU单元)
 * @param nalu_data NALU数据（不含起始码）
 * @param nalu_size NALU大小
 * @param is_keyframe 是否为关键帧
 * @param cts Composition Time (PTS - DTS), 无B帧时为0
 * @param output 输出缓冲区
 * @return Tag Data大小
 */
int build_video_nalu(unsigned char* nalu_data, int nalu_size, int is_keyframe, int cts, unsigned char* output)
{
    int offset = 0;

    // FrameType(4bit) + CodecID(4bit)
    if (is_keyframe) {
        output[offset++] = 0x17;  // 关键帧 + AVC
    }
    else {
        output[offset++] = 0x27;  // 非关键帧 + AVC
    }

    // AVCPacketType: 1 = NALU单元
    output[offset++] = AVC_PACKET_NALU;

    // CompositionTime (3字节, 大端)
    output[offset++] = (cts >> 16) & 0xFF;
    output[offset++] = (cts >> 8) & 0xFF;
    output[offset++] = cts & 0xFF;

    // NALU长度 (4字节, 大端)
    output[offset++] = (nalu_size >> 24) & 0xFF;
    output[offset++] = (nalu_size >> 16) & 0xFF;
    output[offset++] = (nalu_size >> 8) & 0xFF;
    output[offset++] = nalu_size & 0xFF;

    // NALU数据
    memcpy(output + offset, nalu_data, nalu_size);
    offset += nalu_size;

    return offset;
}

/**
 * 构建Script Tag (onMetaData)
 */
int build_metadata_tag(int width, int height, int fps, unsigned char* output)
{
    int offset = 0;

    // Script Tag Data 使用AMF0编码

    // 第1个AMF包: 字符串 "onMetaData"
    output[offset++] = 0x02;  // String类型
    output[offset++] = 0x00;
    output[offset++] = 0x0A;  // 长度10
    memcpy(output + offset, "onMetaData", 10);
    offset += 10;

    // 第2个AMF包: ECMA数组
    output[offset++] = 0x08;  // ECMA数组类型
    output[offset++] = 0x00;
    output[offset++] = 0x00;
    output[offset++] = 0x00;
    output[offset++] = 0x04;  // 数组元素数量: 4个

    // 1. width
    output[offset++] = 0x00;
    output[offset++] = 0x05;  // "width"长度5
    memcpy(output + offset, "width", 5);
    offset += 5;
    output[offset++]              = 0x00;  // Number类型
    output[offset++]              = 0x40;  // Double: width值
    *((double*)(output + offset)) = (double)width;
    offset += 8;

    // 2. height
    output[offset++] = 0x00;
    output[offset++] = 0x06;  // "height"长度6
    memcpy(output + offset, "height", 6);
    offset += 6;
    output[offset++]              = 0x00;  // Number类型
    output[offset++]              = 0x40;  // Double: height值
    *((double*)(output + offset)) = (double)height;
    offset += 8;

    // 3. framerate
    output[offset++] = 0x00;
    output[offset++] = 0x09;  // "framerate"长度9
    memcpy(output + offset, "framerate", 9);
    offset += 9;
    output[offset++]              = 0x00;  // Number类型
    *((double*)(output + offset)) = (double)fps;
    offset += 8;

    // 4. videocodecid
    output[offset++] = 0x00;
    output[offset++] = 0x0C;  // "videocodecid"长度12
    memcpy(output + offset, "videocodecid", 12);
    offset += 12;
    output[offset++]              = 0x00;  // Number类型
    *((double*)(output + offset)) = 7.0;   // AVC = 7
    offset += 8;

    // 结束标记
    output[offset++] = 0x00;
    output[offset++] = 0x00;
    output[offset++] = 0x09;  // AMF对象结束

    return offset;
}

// ==================== RTMP发送函数 ====================

/**
 * 发送完整的FLV Tag
 */
int send_flv_tag(RTMP* rtmp, int tag_type, unsigned char* tag_data, int data_size, int64_t timestamp)
{
    RTMPPacket packet;

    // 初始化RTMP包
    RTMPPacket_Reset(&packet);
    RTMPPacket_Alloc(&packet, data_size);

    packet.m_packetType  = (tag_type == FLV_TAG_TYPE_VIDEO)   ? RTMP_PACKET_TYPE_VIDEO
                           : (tag_type == FLV_TAG_TYPE_AUDIO) ? RTMP_PACKET_TYPE_AUDIO
                                                              : RTMP_PACKET_TYPE_INFO;
    packet.m_nChannel    = 0x04;
    packet.m_headerType  = RTMP_PACKET_SIZE_LARGE;
    packet.m_nTimeStamp  = (uint32_t)timestamp;
    packet.m_nInfoField2 = rtmp->m_stream_id++;
    packet.m_nBodySize   = data_size;
    memcpy(packet.m_body, tag_data, data_size);

    int ret = RTMP_SendPacket(rtmp, &packet, 0);

    RTMPPacket_Free(&packet);

    return ret;
}

// /**
//  * 发送FLV文件头
//  */
// int send_flv_header(RTMPContext* ctx)
// {
//     unsigned char flv_header[13];  // 9字节头 + 4字节PreviousTagSize
//     unsigned char header[9];

//     build_flv_header(header);

//     // FLV头
//     memcpy(flv_header, header, 9);

//     // PreviousTagSize (4字节, 0)
//     flv_header[9]  = 0x00;
//     flv_header[10] = 0x00;
//     flv_header[11] = 0x00;
//     flv_header[12] = 0x00;

//     RTMPPacket packet;
//     RTMPPacket_Reset(&packet);
//     RTMPPacket_Alloc(&packet, 13);

//     packet.m_packetType  = RTMP_PACKET_TYPE_INFO;  // 复用为FLV头标识
//     packet.m_nChannel    = 0x04;
//     packet.m_headerType  = RTMP_PACKET_SIZE_LARGE;
//     packet.m_nTimeStamp  = 0;
//     packet.m_nInfoField2 = ctx->stream_id++;
//     packet.m_nBodySize   = 13;
//     memcpy(packet.m_body, flv_header, 13);

//     int ret = RTMP_SendPacket(ctx->rtmp, &packet, 0);
//     RTMPPacket_Free(&packet);

//     return ret;
// }

/**
 * 发送SPS/PPS序列头
 */
int send_sps_pps(RTMP* rtmp)
{
    if (g_sps_size == 0 || g_pps_size == 0) {
        printf("SPS/PPS not ready\n");
        return -1;
    }

    unsigned char config_record[1024];
    unsigned char video_data[2048];

    // 构建AVCDecoderConfigurationRecord
    int config_size = build_avc_config_record(g_sps_data, g_sps_size, g_pps_data, g_pps_size, config_record);

    // 构建视频Tag Data (序列头)
    int video_data_size = build_video_sequence_header(config_record, config_size, video_data);

    // 发送FLV Tag
    RTMPPacket packet;
    RTMPPacket_Reset(&packet);
    RTMPPacket_Alloc(&packet, video_data_size);

    packet.m_packetType  = RTMP_PACKET_TYPE_VIDEO;
    packet.m_nChannel    = 0x04;
    packet.m_headerType  = RTMP_PACKET_SIZE_MEDIUM;
    packet.m_nTimeStamp  = 0;
    packet.m_nInfoField2 = rtmp->m_stream_id++;
    packet.m_nBodySize   = video_data_size;
    memcpy(packet.m_body, video_data, video_data_size);

    int ret = RTMP_SendPacket(rtmp, &packet, 0);

    RTMPPacket_Free(&packet);
    // int ret = send_flv_tag(ctx, FLV_TAG_TYPE_VIDEO, video_data, video_data_size, 0);

    if (ret) {
        printf("SPS/PPS sequence header sent successfully\n");
        g_sps_pps_sent = 1;
    }

    return ret;
}

// /**
//  * 发送Metadata
//  */
// int send_metadata(RTMPContext* ctx)
// {
//     unsigned char metadata[1024];

//     int metadata_size = build_metadata_tag(ctx->video_width, ctx->video_height, ctx->video_fps, metadata);

//     return send_flv_tag(ctx, FLV_TAG_TYPE_SCRIPT, metadata, metadata_size, 0);
// }

/**
 * 获取当前时间戳（毫秒）
 */
int64_t get_current_time_ms()
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// ==================== RTMP连接函数 ====================

// int rtmp_connect(RTMPContext* ctx, const char* url)
// {
//     ctx->rtmp = RTMP_Alloc();
//     if (!ctx->rtmp)
//         return -1;

//     RTMP_Init(ctx->rtmp);
//     ctx->rtmp->Link.timeout = 3;

//     if (!RTMP_SetupURL(ctx->rtmp, (char*)url)) {
//         RTMP_Free(ctx->rtmp);
//         return -1;
//     }

//     RTMP_EnableWrite(ctx->rtmp);

//     if (!RTMP_Connect(ctx->rtmp, NULL)) {
//         RTMP_Free(ctx->rtmp);
//         return -1;
//     }

//     ctx->stream_id = 0;
//     // ctx->rtmp->m_outChunkSize
//     if (!RTMP_ConnectStream(ctx->rtmp, 0)) {
//         RTMP_Close(ctx->rtmp);
//         RTMP_Free(ctx->rtmp);
//         return -1;
//     }

//     ctx->start_time = get_current_time_ms();

//     printf("RTMP connected: %s\n", url);
//     return 0;
// }

int h264_to_rtmp_push(RTMP* rtmp, unsigned char* data, size_t size, int64_t timestamp)
{
    int            sock = RTMP_Socket(rtmp);
    struct timeval old_tv, new_tv;
    socklen_t      len = sizeof(old_tv);

    if (sock >= 0) {
        // 获取原始设置
        getsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (char*)&old_tv, &len);

        // 设置新的超时时间（例如1秒）
        new_tv.tv_sec  = 0;
        new_tv.tv_usec = 65*1000;
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*)&new_tv, sizeof(new_tv));
    }
    for (int i = 0; i <= size - 4;) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
            int len = size - i - 4;
            for (int j = i + 4; j <= size - 4; j++) {
                if (data[j] == 0 && data[j + 1] == 0 && data[j + 2] == 0 && data[j + 3] == 1) {
                    len = j - i - 4;
                    break;
                }
            }

            uint8_t* raw = &data[i + 4];

            unsigned char nalu_type = raw[0] & 0x1F;
            size_t        nalu_size = len;

            switch (nalu_type) {
                case NALU_TYPE_SPS:
                    // printf("Found SPS, size=%d\n", nalu_size);
                    memcpy(g_sps_data, raw, nalu_size);
                    g_sps_size = nalu_size;
                    break;

                case NALU_TYPE_PPS:
                    // printf("Found PPS, size=%d\n", nalu_size);
                    memcpy(g_pps_data, raw, nalu_size);
                    g_pps_size = nalu_size;
                    break;

                case NALU_TYPE_IDR:
                    // printf("Found IDR, size=%d\n", nalu_size);
                    // 确保在第一个IDR帧前发送SPS/PPS
                    if (!g_sps_pps_sent && g_sps_size > 0 && g_pps_size > 0) {
                        if (send_sps_pps(rtmp) < 0)
                            return -1;
                    }

                    // 发送关键帧
                    {
                        unsigned char video_data[512 * 1024];
                        int           video_data_size = build_video_nalu(raw, nalu_size, 1, 0, video_data);
                        if (send_flv_tag(rtmp, FLV_TAG_TYPE_VIDEO, video_data, video_data_size, timestamp)) {
                            // printf("Sent IDR frame, frame=%d, size=%d, ts=%lld\n", rtmp->m_stream_id, nalu_size,
                            //        timestamp);
                        }
                        else
                            return -1;
                    }
                    break;

                case NALU_TYPE_NON_IDR:
                    // 发送非关键帧
                    {
                        unsigned char video_data[512 * 1024];
                        int           video_data_size = build_video_nalu(raw, nalu_size, 0, 0, video_data);

                        if (send_flv_tag(rtmp, FLV_TAG_TYPE_VIDEO, video_data, video_data_size, timestamp)) {
                            // printf("Sent P/B frame, frame=%d, size=%d, ts=%lld\n", rtmp->m_stream_id, nalu_size,
                            //        timestamp);
                        }
                        else
                            return -1;
                    }
                    break;

                default:
                    // 其他NALU类型忽略
                    printf("Ignored NALU type=%d, size=%d\n", nalu_type, nalu_size);
                    return -1;
            }
            i = i + len + 4;
        }
        else
            i++;
    }
    return 0;
}
// ==================== 主流程 ====================
