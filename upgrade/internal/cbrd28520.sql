--
--  Copyright 2016 CUBRID Corporation
--
--   Licensed under the Apache License, Version 2.0 (the "License");
--   you may not use this file except in compliance with the License.
--   You may obtain a copy of the License at
--
--       http://www.apache.org/licenses/LICENSE-2.0
--
--   Unless required by applicable law or agreed to in writing, software
--   distributed under the License is distributed on an "AS IS" BASIS,
--   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
--   See the License for the specific language governing permissions and
--   limitations under the License.
--
-- CBRD-28520: db_class and information_schema.tables read the time and the strategy of the last statistics
-- collection from the class statistics (last_analyzed (), analyzed_strategy ()), so _db_class drops its copies.
-- Same definition as system_catalog_initializer::get_class (schema_system_catalog_install.cpp).
ALTER TABLE _db_class DROP COLUMN statistics_strategy;
ALTER TABLE _db_class DROP COLUMN checked_time;
