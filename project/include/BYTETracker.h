#pragma once

#include "STrack.h"
#include "YOLOv5Detector.h"


class BYTETracker
{
public:
    EIGEN_MAKE_ALIGNED_OPERATOR_NEW
	BYTETracker(int frame_rate = 30, int track_buffer = 30);
	~BYTETracker();

	 std::vector<STrack, Eigen::aligned_allocator<STrack>> update(const  std::vector<detect_result>& objects);
    cv::Scalar get_color(int idx);
	size_t removed_count() const { return removed_stracks.size(); }

private:
	 std::vector<STrack*> joint_stracks( std::vector<STrack*> &tlista,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &tlistb);
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> joint_stracks( std::vector<STrack, Eigen::aligned_allocator<STrack>> &tlista,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &tlistb);

	 std::vector<STrack, Eigen::aligned_allocator<STrack>> sub_stracks( std::vector<STrack, Eigen::aligned_allocator<STrack>> &tlista,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &tlistb);
	void remove_duplicate_stracks( std::vector<STrack, Eigen::aligned_allocator<STrack>> &resa,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &resb,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &stracksa,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &stracksb);

	void linear_assignment( std::vector< std::vector<float> > &cost_matrix, int cost_matrix_size, int cost_matrix_size_size, float thresh,
		 std::vector< std::vector<int> > &matches,  std::vector<int> &unmatched_a,  std::vector<int> &unmatched_b);
	 std::vector< std::vector<float> > iou_distance( std::vector<STrack*> &atracks,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &btracks, int &dist_size, int &dist_size_size);
	 std::vector< std::vector<float> > iou_distance( std::vector<STrack, Eigen::aligned_allocator<STrack>> &atracks,  std::vector<STrack, Eigen::aligned_allocator<STrack>> &btracks);
	 std::vector< std::vector<float> > ious( std::vector< std::vector<float> > &atlbrs,  std::vector< std::vector<float> > &btlbrs);

	double lapjv(const  std::vector< std::vector<float> > &cost,  std::vector<int> &rowsol,  std::vector<int> &colsol, 
		bool extend_cost = false, float cost_limit = LONG_MAX, bool return_cost = true);

private:

	float track_thresh;
	float high_thresh;
	float match_thresh;
	int frame_id;
	int max_time_lost;

	 std::vector<STrack, Eigen::aligned_allocator<STrack>> tracked_stracks;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> lost_stracks;
	 std::vector<STrack, Eigen::aligned_allocator<STrack>> removed_stracks;
	byte_kalman::ByteKalmanFilter kalman_filter;
};
