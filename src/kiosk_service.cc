#include "kiosk_service.h"

#include <algorithm>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

using grpc::ServerContext;
using grpc::Status;
using grpc::StatusCode;
using kiosk::CreateMovieRequest;
using kiosk::CreateMovieResponse;
using kiosk::DeleteMovieRequest;
using kiosk::DeleteMovieResponse;
using kiosk::GetMovieRequest;
using kiosk::GetMovieResponse;
using kiosk::HealthCheckRequest;
using kiosk::HealthCheckResponse;
using kiosk::ListMoviesRequest;
using kiosk::ListMoviesResponse;
using kiosk::Movie;
using kiosk::UpdateMovieRequest;
using kiosk::UpdateMovieResponse;

namespace {

// Column order must match rowToMovie().
constexpr const char* kMovieColumns =
    "id, name, release_year, description, duration, rating, "
    "to_char(created_at, 'YYYY-MM-DD\"T\"HH24:MI:SS'), "
    "to_char(updated_at, 'YYYY-MM-DD\"T\"HH24:MI:SS')";

constexpr const char* kSearchFilter =
    " WHERE name ILIKE '%' || $1 || '%' OR description ILIKE '%' || $1 || '%'";

// Appended to kMovieColumns by ListMovies so the page and its total come from
// one snapshot. Read from column index 8.
constexpr const char* kTotalColumn = ", COUNT(*) OVER ()";

Movie rowToMovie(const pqxx::row& row) {
  Movie movie;
  movie.set_id(row[0].as<int32_t>());
  movie.set_name(row[1].as<std::string>());
  movie.set_release_year(row[2].as<int32_t>());
  movie.set_description(row[3].as<std::string>(""));
  movie.set_duration(row[4].as<int32_t>());
  movie.set_rating(row[5].as<std::string>(""));
  movie.set_created_at(row[6].as<std::string>(""));
  movie.set_updated_at(row[7].as<std::string>(""));
  return movie;
}

// Escapes LIKE wildcards so a search for "100%" matches literally.
std::string escapeLike(const std::string& input) {
  std::string escaped;
  escaped.reserve(input.size());
  for (char c : input) {
    if (c == '%' || c == '_' || c == '\\') {
      escaped += '\\';
    }
    escaped += c;
  }
  return escaped;
}

std::optional<std::string> nonEmpty(const std::string& value) {
  if (value.empty()) {
    return std::nullopt;
  }
  return value;
}

// Counts characters rather than bytes, as PostgreSQL's VARCHAR(n) does.
// Protobuf has already checked that string fields are valid UTF-8.
size_t utf8Length(const std::string& value) {
  return static_cast<size_t>(std::count_if(value.begin(), value.end(), [](char c) {
    return (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  }));
}

Status invalid(const std::string& message) {
  return Status(StatusCode::INVALID_ARGUMENT, message);
}

Status validateName(const std::string& name) {
  if (name.empty()) {
    return invalid("Movie name is required");
  }
  return Status::OK;
}

Status validateReleaseYear(int32_t year) {
  if (year < KioskServiceImpl::kMinReleaseYear || year > KioskServiceImpl::kMaxReleaseYear) {
    return invalid("release_year must be between " +
                   std::to_string(KioskServiceImpl::kMinReleaseYear) + " and " +
                   std::to_string(KioskServiceImpl::kMaxReleaseYear));
  }
  return Status::OK;
}

Status validateDuration(int32_t duration) {
  if (duration < 0) {
    return invalid("duration must not be negative");
  }
  return Status::OK;
}

Status validateRating(const std::string& rating) {
  if (utf8Length(rating) > KioskServiceImpl::kMaxRatingLength) {
    return invalid("rating must be at most " + std::to_string(KioskServiceImpl::kMaxRatingLength) +
                   " characters");
  }
  return Status::OK;
}

// Returns the first failing status, or OK.
Status firstError(std::initializer_list<Status> statuses) {
  for (const Status& status : statuses) {
    if (!status.ok()) {
      return status;
    }
  }
  return Status::OK;
}

// Maps database failures onto gRPC status codes and logs them server-side.
Status dbError(const char* rpc, const std::exception& e) {
  std::cerr << rpc << " failed: " << e.what() << "\n";
  if (dynamic_cast<const DBUnavailableException*>(&e) != nullptr) {
    return Status(StatusCode::UNAVAILABLE, "Database unavailable");
  }
  return Status(StatusCode::INTERNAL, "Database error");
}

}  // namespace

KioskServiceImpl::KioskServiceImpl(DB& db) : db(db) {}

Status KioskServiceImpl::GetMovie(ServerContext* /*context*/, const GetMovieRequest* request,
                                  GetMovieResponse* response) {
  if (request->id() <= 0) {
    return Status(StatusCode::INVALID_ARGUMENT, "id must be positive");
  }

  try {
    pqxx::result result =
        db.exec(std::string("SELECT ") + kMovieColumns + " FROM movie WHERE id = $1",
                pqxx::params{request->id()});
    if (result.empty()) {
      return Status(StatusCode::NOT_FOUND, "Movie not found");
    }

    *response->mutable_movie() = rowToMovie(result[0]);
    response->set_success(true);
    response->set_message("Movie retrieved successfully");
    return Status::OK;
  } catch (const std::exception& e) {
    return dbError("GetMovie", e);
  }
}

Status KioskServiceImpl::ListMovies(ServerContext* /*context*/, const ListMoviesRequest* request,
                                    ListMoviesResponse* response) {
  if (request->limit() < 0 || request->offset() < 0) {
    return Status(StatusCode::INVALID_ARGUMENT, "limit and offset must not be negative");
  }
  const int32_t limit =
      request->limit() == 0 ? kDefaultPageSize : std::min(request->limit(), kMaxPageSize);
  const int32_t offset = request->offset();
  const bool hasSearch = !request->search_query().empty();
  const std::string pattern = escapeLike(request->search_query());

  try {
    std::string sql = std::string("SELECT ") + kMovieColumns + kTotalColumn + " FROM movie";
    std::string countSql = "SELECT COUNT(*) FROM movie";
    pqxx::params params;
    pqxx::params countParams;
    if (hasSearch) {
      sql += kSearchFilter;
      countSql += kSearchFilter;
      params.append(pattern);
      countParams.append(pattern);
    }
    const int nextParam = hasSearch ? 2 : 1;
    sql += " ORDER BY id DESC LIMIT $" + std::to_string(nextParam) + " OFFSET $" +
           std::to_string(nextParam + 1);
    params.append(limit);
    params.append(offset);

    pqxx::result rows = db.exec(sql, params);
    int32_t total = 0;
    if (!rows.empty()) {
      total = rows[0][8].as<int32_t>();
    } else if (offset > 0) {
      // Paged past the end: no row carries the total, so count separately.
      total = db.exec(countSql, countParams)[0][0].as<int32_t>();
    }

    for (const auto& row : rows) {
      *response->add_movies() = rowToMovie(row);
    }
    response->set_total_count(total);
    response->set_success(true);
    response->set_message("Movies retrieved successfully");
    return Status::OK;
  } catch (const std::exception& e) {
    return dbError("ListMovies", e);
  }
}

Status KioskServiceImpl::CreateMovie(ServerContext* /*context*/, const CreateMovieRequest* request,
                                     CreateMovieResponse* response) {
  if (Status status =
          firstError({validateName(request->name()), validateReleaseYear(request->release_year()),
                      validateDuration(request->duration()), validateRating(request->rating())});
      !status.ok()) {
    return status;
  }

  try {
    pqxx::result result = db.exec(
        std::string("INSERT INTO movie (name, release_year, description, duration, rating) "
                    "VALUES ($1, $2, $3, $4, $5) RETURNING ") +
            kMovieColumns,
        pqxx::params{request->name(), request->release_year(), nonEmpty(request->description()),
                     request->duration(), nonEmpty(request->rating())});

    *response->mutable_movie() = rowToMovie(result.at(0));
    response->set_success(true);
    response->set_message("Movie created successfully");
    return Status::OK;
  } catch (const std::exception& e) {
    return dbError("CreateMovie", e);
  }
}

Status KioskServiceImpl::UpdateMovie(ServerContext* /*context*/, const UpdateMovieRequest* request,
                                     UpdateMovieResponse* response) {
  if (request->id() <= 0) {
    return Status(StatusCode::INVALID_ARGUMENT, "id must be positive");
  }

  // Only fields the client set are written. Column names are fixed strings;
  // every value is bound as a parameter ($1 is the id).
  std::vector<std::string> assignments;
  pqxx::params params;
  params.append(request->id());
  auto assign = [&](const char* column, auto value) {
    params.append(std::move(value));
    assignments.push_back(std::string(column) + " = $" + std::to_string(assignments.size() + 2));
  };

  if (request->has_name()) {
    if (Status status = validateName(request->name()); !status.ok()) {
      return status;
    }
    assign("name", request->name());
  }
  if (request->has_release_year()) {
    if (Status status = validateReleaseYear(request->release_year()); !status.ok()) {
      return status;
    }
    assign("release_year", request->release_year());
  }
  if (request->has_duration()) {
    if (Status status = validateDuration(request->duration()); !status.ok()) {
      return status;
    }
    assign("duration", request->duration());
  }
  // An empty description or rating clears the column.
  if (request->has_description()) {
    assign("description", nonEmpty(request->description()));
  }
  if (request->has_rating()) {
    if (Status status = validateRating(request->rating()); !status.ok()) {
      return status;
    }
    assign("rating", nonEmpty(request->rating()));
  }
  if (assignments.empty()) {
    return Status(StatusCode::INVALID_ARGUMENT, "No fields to update");
  }

  std::string sql = "UPDATE movie SET ";
  for (const std::string& assignment : assignments) {
    sql += assignment + ", ";
  }
  sql += std::string("updated_at = CURRENT_TIMESTAMP WHERE id = $1 RETURNING ") + kMovieColumns;

  try {
    pqxx::result result = db.exec(sql, params);
    if (result.empty()) {
      return Status(StatusCode::NOT_FOUND, "Movie not found");
    }

    *response->mutable_movie() = rowToMovie(result[0]);
    response->set_success(true);
    response->set_message("Movie updated successfully");
    return Status::OK;
  } catch (const std::exception& e) {
    return dbError("UpdateMovie", e);
  }
}

Status KioskServiceImpl::DeleteMovie(ServerContext* /*context*/, const DeleteMovieRequest* request,
                                     DeleteMovieResponse* response) {
  if (request->id() <= 0) {
    return Status(StatusCode::INVALID_ARGUMENT, "id must be positive");
  }

  try {
    pqxx::result result =
        db.exec("DELETE FROM movie WHERE id = $1 RETURNING id", pqxx::params{request->id()});
    if (result.empty()) {
      return Status(StatusCode::NOT_FOUND, "Movie not found");
    }

    response->set_success(true);
    response->set_message("Movie deleted successfully");
    return Status::OK;
  } catch (const std::exception& e) {
    return dbError("DeleteMovie", e);
  }
}

Status KioskServiceImpl::HealthCheck(ServerContext* /*context*/,
                                     const HealthCheckRequest* /*request*/,
                                     HealthCheckResponse* response) {
  const bool healthy = db.ping();
  response->set_healthy(healthy);
  response->set_message(healthy ? "Service is healthy" : "Database unreachable");
  return Status::OK;
}
