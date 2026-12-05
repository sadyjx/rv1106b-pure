#pragma once

#include <opencv2/opencv.hpp>
#include <opencv2/imgproc.hpp>
#include <fstream>
#include <sstream>
class detect_result
{
public:
    EIGEN_MAKE_ALIGNED_OPERATOR_NEW
    int classId;
    float confidence;
    cv::Rect_<float> box;
};

